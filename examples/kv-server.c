#define _GNU_SOURCE
#include "config.h"

#include "kv.h"

#include "kv-app.h"
#include "kv-connections.h"
#include "vsr-io.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <unistd.h>

/*
 * A node: one process, one thread, one engine and one replica, driven by
 * vsr_io_run. The engine runs the protocol, the network between the nodes and
 * the log. It hands over what only the application can do, as ops, in the step
 * hook: execute committed commands (APPLY), answer a client (REPLY), take back
 * memory it lent (RELEASE). Every op with an ID gets one COMPLETE event.
 */

#define MILLISECOND UINT64_C(1000000)
#define KIB UINT64_C(1024)
#define MIB (1024 * KIB)

/* The owner tags of the ring's records. */
enum owner { OWNER_ENGINE = 1, OWNER_CONNECTIONS, OWNER_SIGNAL };

/* Identical on every node. A cluster's ID tells its messages and its logs from
 * those of another one; a service with more than one cluster would draw it. */
static const struct vsr_id cluster = {UINT64_C(0x6578616d706c6573),
                                      UINT64_C(0x6b762d7365727665)};

/* -------------------------------------------------------------------------
 * Sizes
 *
 * The payload pool and the tail ring are registered with the kernel, so they
 * are locked memory. That counts against RLIMIT_MEMLOCK, which is often 8 MiB
 * for all processes of a user together, so three nodes of one user have to
 * share it: 2.5 MiB for a node is the most they can take.
 *
 * A slab has to hold the largest frame and the largest record of the log,
 * which are mostly the results of one batch: hence batches of 4 entries.
 * ---------------------------------------------------------------------- */

#define SLAB_BYTES (32 * KIB)
#define BATCH_ENTRIES 4u
#define MANIFEST_BYTES 64u /* Of snapshots, which this service never takes. */

/* What the core holds of others' memory: received messages, loaded log entries,
 * requests and results. Each needs a slab for as long, so this is most of the
 * pool. The log's cache alone holds one for each of its entries. */
#define INPUT_LEASES 24u
#define LOG_CACHE_ENTRIES 12u

/* REQUEST events that the engine queues for the core. */
#define EVENTS KV_CONNECTIONS

/* Two for each other node, since both ends may dial at once, and one for a
 * stream. */
#define LINKS 6u
#define STREAMS 1u
#define STREAM_WINDOW 1u

/* The pool's shares ("Sizing rules" of vsr-io.h): the engine's reserve, the
 * receive ring, and one slab for each lease. */
#define SLABS                                                                  \
    ((LINKS + STREAMS * STREAM_WINDOW + 4 + 1) + (LINKS + STREAMS + 4) +       \
     (INPUT_LEASES + EVENTS))

/* The slots of the engine's files: its listener, the links, the stream's file,
 * and the store's: the log, its directory and up to six clients files. */
#define FILE_SLOTS (1 + LINKS + STREAMS + 8)

/* Every transaction is an entry of the log, and no checkpoint ever empties it.
 * An entry counts as 20 KiB of it, by "The smallest log" of vsr-io.h, until it
 * is written, and then as what it took. So the segments hold 60,000
 * transactions however they fall, and the index has place for some more. */
#define MAX_ENTRIES 65536u
#define SEGMENT_BYTES (16 * MIB)
#define MAX_SEGMENTS 80u

/* One record of the store for each client process that ever came. */
#define MAX_CLIENTS 4096u

/* -------------------------------------------------------------------------
 * Memory that the core borrows
 *
 * An event with data lends a whole graph of objects to the core, until a
 * RELEASE op gives its lease back. That can be long after the reply: the core
 * keeps the request while the entry is in its log cache. So neither can live in
 * a connection. The pools have one place for every lease that the core can
 * hold, plus, for requests, those the engine has queued.
 * ---------------------------------------------------------------------- */

struct request_loan {
    bool held;
    uint64_t route;
    struct vsr_request request;
    struct vsr_blob body;
    struct vsr_span span;
    char command[KV_COMMAND_BYTES];
};

struct results_loan {
    bool held;
    struct vsr_applied applied;
    struct vsr_value values[BATCH_ENTRIES];
    struct vsr_span spans[BATCH_ENTRIES];
    char bytes[BATCH_ENTRIES][KV_RESULT_BYTES];
};

#define REQUEST_LOANS (INPUT_LEASES + EVENTS)
#define RESULTS_LOANS INPUT_LEASES

/* Lease IDs: 1 to REQUEST_LOANS for requests, then those for results. */

struct server {
    const struct kv_server_options *options;
    int exit_status;

    /* The host's memory, each from aligned_alloc. */
    void *ring_memory;
    struct vsr_io_region engine_memory;
    struct vsr_io_region pool_memory;
    struct vsr_io_region replica_memory;
    struct vsr_io_region tail_memory;

    struct vsr_io_executor ring; /* ops is NULL without one. */
    struct vsr_io *io;
    struct vsr_io_replica *replica; /* NULL once detached. */

    int signal_fd;
    struct signalfd_siginfo signal;
    bool signal_armed;

    /* The stop, in order: each is set once. */
    bool stopping; /* STOP is to be submitted, or was. */
    bool stop_sent;
    bool stopped; /* The core is STOPPED. */

    /* Routes are numbered in the order of their REQUESTs, from 1. */
    uint64_t routes;
    uint64_t routes_taken; /* The core surely has taken those up to here. */

    int32_t engine_waiting; /* As last logged. */

    struct kv_connections connections;
    struct request_loan requests[REQUEST_LOANS];
    struct results_loan results[RESULTS_LOANS];
    struct kv_map map;
};

/* -------------------------------------------------------------------------
 * The log on stderr
 * ---------------------------------------------------------------------- */

static uint32_t log_node;

void kv_log(const char *format, ...)
{
    char line[512];
    va_list arguments;

    va_start(arguments, format);
    (void)vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    /* One write, so that nodes with one stderr don't mix their lines. */
    fprintf(stderr, "kv %" PRIu32 ": %s\n", log_node, line);
}

/* Ends the process with status 1, in the order of any other stop. */
__attribute__((format(printf, 2, 3))) static void fail(struct server *s,
                                                       const char *format, ...)
{
    char line[256];
    va_list arguments;

    va_start(arguments, format);
    (void)vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    kv_log("failed: %s", line);
    s->exit_status = KV_FAILED;
    s->stopping = true;
}

static const char *state_name(uint32_t state)
{
    static const char *const names[] = {[VSR_STATE_STARTING] = "starting",
                                        [VSR_STATE_WARMING] = "warming",
                                        [VSR_STATE_RECOVERING] = "recovering",
                                        [VSR_STATE_NORMAL] = "normal",
                                        [VSR_STATE_VIEW_CHANGE] = "view change",
                                        [VSR_STATE_TRANSITIONING] =
                                            "transitioning",
                                        [VSR_STATE_RETIRED] = "retired",
                                        [VSR_STATE_FAILED] = "failed",
                                        [VSR_STATE_STOPPING] = "stopping",
                                        [VSR_STATE_STOPPED] = "stopped"};

    return state < sizeof(names) / sizeof(names[0]) ? names[state] : "unknown";
}

static const char *failure_name(uint32_t code)
{
    static const char *const names[] = {
        [VSR_FAILURE_NONE] = "nothing",
        [VSR_FAILURE_IDENTITY] = "identity",
        [VSR_FAILURE_STORAGE] = "storage",
        [VSR_FAILURE_APPLICATION] = "application",
        [VSR_FAILURE_SNAPSHOT] = "snapshot",
        [VSR_FAILURE_EXHAUSTED] = "a counter or the clock is exhausted",
        [VSR_FAILURE_INVARIANT] = "a broken invariant"};

    return code < sizeof(names) / sizeof(names[0]) ? names[code] : "unknown";
}

static void log_waiting(uint32_t waiting, int32_t disk)
{
    const uint32_t waits = VSR_WAITING_STORE | VSR_WAITING_LOAD |
                           VSR_WAITING_ROOM | VSR_WAITING_QUORUM;
    if ((waiting & waits) != 0) {
        kv_log("waiting for:%s%s%s%s",
               (waiting & VSR_WAITING_STORE) != 0 ? " a write" : "",
               (waiting & VSR_WAITING_LOAD) != 0 ? " a read" : "",
               (waiting & VSR_WAITING_ROOM) != 0 ? " room in the log" : "",
               (waiting & VSR_WAITING_QUORUM) != 0 ? " a quorum" : "");
    }
    if ((waiting & VSR_WAITING_RECOVERIES) != 0) {
        kv_log("suspected group loss: verify recovery needs before replacing "
               "the group");
    }
    if (disk != 0) {
        kv_log("waiting for the disk: %s", strerror(disk));
    }
}

/* -------------------------------------------------------------------------
 * The replica's ops
 * ---------------------------------------------------------------------- */

static struct vsr_io_event core_event(struct server *s, uint32_t type,
                                      uint64_t id, const void *data,
                                      uint64_t lease)
{
    struct vsr_io_event event;

    memset(&event, 0, sizeof(event));
    event.replica = s->replica;
    event.kind = VSR_IO_EVENT_CORE;
    event.event.type = type;
    event.event.id = id;
    event.event.data = data;
    event.event.lease = lease;
    return event;
}

static struct vsr_io_event complete(struct server *s, const struct vsr_op *op,
                                    int32_t status)
{
    struct vsr_io_event event =
        core_event(s, VSR_EVENT_COMPLETE, op->id, NULL, 0);

    event.event.status = status;
    return event;
}

static void apply_entry(struct server *s, const struct vsr_entry *entry,
                        struct results_loan *loan, uint32_t i)
{
    struct vsr_value *value = &loan->values[i];
    const struct vsr_blob *body = entry->body;
    char command[KV_COMMAND_BYTES];
    size_t size = 0;
    enum kv_code code;

    memset(value, 0, sizeof(*value));
    if (entry->type != VSR_REQUEST_COMMAND) {
        return; /* The protocol's own entry: no effect, an empty result. */
    }
    /* The command comes in as many pieces as it was received or loaded in. Its
     * size is at most command_bytes, which the core checks. */
    for (uint32_t j = 0; j < body->count; ++j) {
        memcpy(command + size, body->spans[j].data, body->spans[j].size);
        size += body->spans[j].size;
    }
    code = kv_execute(&s->map, command, size, loan->bytes[i],
                      &loan->spans[i].size);
    value->code = (int32_t)code;
    if (loan->spans[i].size > 0) { /* An empty blob has no span. */
        loan->spans[i].data = loan->bytes[i];
        value->data.spans = &loan->spans[i];
        value->data.count = 1;
        value->data.size = loan->spans[i].size;
    }
}

static struct vsr_io_event apply(struct server *s, const struct vsr_op *op)
{
    const struct vsr_apply *apply = op->data;
    uint32_t index = 0;
    struct results_loan *loan;

    /* The core reserves a lease for the results before it emits the op. */
    while (index < RESULTS_LOANS && s->results[index].held) {
        index++;
    }
    if (index == RESULTS_LOANS || apply->batch.count > BATCH_ENTRIES) {
        fail(s, "an APPLY without a place for its results");
        return complete(s, op, VSR_IO_FAILED);
    }
    loan = &s->results[index];
    loan->held = true;
    for (uint32_t i = 0; i < apply->batch.count; ++i) {
        apply_entry(s, &apply->batch.entries[i], loan, i);
    }
    memset(&loan->applied, 0, sizeof(loan->applied));
    loan->applied.results = loan->values;
    loan->applied.count = apply->batch.count;
    return core_event(s, VSR_EVENT_COMPLETE, op->id, &loan->applied,
                      REQUEST_LOANS + 1 + index);
}

static void release(struct server *s, uint64_t lease)
{
    if (lease > REQUEST_LOANS) {
        s->results[lease - REQUEST_LOANS - 1].held = false;
        return;
    }
    s->requests[lease - 1].held = false;
    if (s->requests[lease - 1].route > s->routes_taken) {
        s->routes_taken = s->requests[lease - 1].route;
    }
}

/* Executes an op. Returns whether it has a completion, in *event. */
static bool execute(struct server *s, const struct vsr_op *op,
                    struct vsr_io_event *event)
{
    const struct vsr_snapshot_task *task = op->data;

    switch (op->type) {
    case VSR_OP_RELEASE:
        release(s, op->arg);
        return false;
    case VSR_OP_APPLY:
        *event = apply(s, op);
        return true;
    case VSR_OP_REPLY:
        if (op->arg > s->routes_taken) {
            s->routes_taken = op->arg;
        }
        /* It copies the reply, so the op is done at once. */
        kv_connections_reply(&s->connections, op->arg, op->data);
        *event = complete(s, op, VSR_IO_OK);
        return true;
    case VSR_OP_SNAPSHOT_INSTALL:
        if (task->checkpoint == NULL) { /* Comes before the first APPLY. */
            kv_reset(&s->map);
            *event = complete(s, op, VSR_IO_OK);
            return true;
        }
        break;
    case VSR_OP_SNAPSHOT_CAPTURE:
        /* checkpoint_interval is 0, so only a full log asks for one. */
        fail(s,
             "the log is full, after %" PRIu64
             " operations, and this service takes no snapshots",
             task->op);
        *event = complete(s, op, VSR_IO_FAILED);
        return true;
    default:
        break;
    }
    fail(s, "this service doesn't support operation %" PRIu32 " of the core",
         op->type);
    *event = complete(s, op, VSR_IO_FAILED);
    return true;
}

static void note_status(struct server *s, const struct vsr_status *status)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(s->replica, NULL, &store);
    kv_log("%s, view %" PRIu64 ", primary %" PRIu64 ", committed %" PRIu64,
           state_name(status->state), status->view, status->primary,
           status->committed);
    log_waiting(status->waiting, store.waiting);
    if (status->state == VSR_STATE_FAILED && s->exit_status == KV_DONE) {
        if (store.refused == VSR_IO_STORE_REFUSED_USED) {
            fail(s, "%s isn't empty: a node ran there", s->options->directory);
        } else if (store.error != 0) {
            fail(s, "the log in %s: %s", s->options->directory,
                 strerror(-store.error));
        } else {
            fail(s, "the replica: %s", failure_name(status->failure.code));
        }
    }
    s->stopped = s->stopped || status->state == VSR_STATE_STOPPED;
}

/* -------------------------------------------------------------------------
 * Requests
 * ---------------------------------------------------------------------- */

/* Submits the next request, if there is one and a place for it. */
static bool take_request(struct server *s, struct vsr_io_event *event)
{
    struct kv_connection *connection;
    struct kv_request request;
    struct request_loan *loan;
    uint32_t index = 0;

    /* The engine's queue must never be full. The REQUEST it refused would wait
     * in front of later COMPLETEs, the very ones that it may wait for
     * (docs/design/open/run-loop-completion-behind-requests.md). Connections
     * alone don't bound the queue: a retry frees the place of an attempt that
     * may still be in it. */
    if (s->routes - s->routes_taken >= EVENTS) {
        return false;
    }
    while (index < REQUEST_LOANS && s->requests[index].held) {
        index++;
    }
    if (index == REQUEST_LOANS) {
        return false; /* The next RELEASE brings another step. */
    }
    connection = kv_connections_ready(&s->connections, &request);
    if (connection == NULL) {
        return false;
    }
    loan = &s->requests[index];
    memset(loan, 0, sizeof(*loan));
    loan->held = true;
    loan->route = ++s->routes;
    loan->request.id = request.id;
    loan->request.epoch = request.epoch;
    loan->request.type = VSR_REQUEST_COMMAND;
    loan->request.body = &loan->body;
    if (request.command_size > 0) {
        memcpy(loan->command, request.command, request.command_size);
        loan->span.data = loan->command;
        loan->span.size = request.command_size;
        loan->body.spans = &loan->span;
        loan->body.count = 1;
        loan->body.size = request.command_size;
    }
    kv_connections_submitted(&s->connections, connection, loan->route);
    *event = core_event(s, VSR_EVENT_REQUEST, loan->route, &loan->request,
                        index + 1);
    return true;
}

/* -------------------------------------------------------------------------
 * The loop's hooks
 * ---------------------------------------------------------------------- */

static uint64_t now(const struct server *s)
{
    return s->ring.ops->now(s->ring.ctx);
}

/* The stop of include/vsr-io.h: STOP, then detach once the core is STOPPED and
 * the store has written what it holds, then close. vsr_io_run returns when the
 * engine is closed. Returns the events it added. */
static uint32_t stop(struct server *s, struct vsr_io_event *event)
{
    int rc;

    s->connections.closing = true;
    if (!s->stop_sent) {
        s->stop_sent = true;
        kv_log("stopping");
        *event = core_event(s, VSR_EVENT_STOP, 0, NULL, 0);
        return 1;
    }
    if (!s->stopped || s->replica == NULL) {
        return 0;
    }
    rc = vsr_io_detach(s->replica);
    if (rc == VSR_EBUSY) {
        return 0;
    }
    if (rc != VSR_OK || vsr_deinit(vsr_io_replica_core(s->replica)) != VSR_OK ||
        vsr_io_close(s->io) != VSR_OK) {
        kv_log("failed: a stopped replica can't be detached");
        s->exit_status = KV_FAILED;
    }
    s->replica = NULL;
    return 0;
}

static uint32_t hook_step(void *ctx, const struct vsr_io_op *ops,
                          uint32_t count, struct vsr_io_event *events,
                          uint32_t capacity)
{
    struct server *s = ctx;
    uint32_t added = 0;

    /* capacity is limits.ops + limits.events, less the events that the engine
     * hasn't taken. There are none (take_request), so all that follows fits. */
    for (uint32_t i = 0; i < count && added < capacity; ++i) {
        if (ops[i].kind == VSR_IO_OP_STATUS) {
            note_status(s, ops[i].op.data);
        } else if (ops[i].kind == VSR_IO_OP_CORE &&
                   execute(s, &ops[i].op, &events[added])) {
            added++;
        }
    }
    /* COMPLETEs first, so that no request is ever in front of one. */
    if (s->stopping) {
        if (added < capacity) {
            added += stop(s, &events[added]);
        }
    } else {
        while (added < capacity && take_request(s, &events[added])) {
            added++;
        }
    }
    /* The legacy loop may skip hook_prepare when its SQ batch is full, but
     * always calls this hook before waiting. */
    kv_connections_flush(&s->connections);
    return added;
}

static void hook_complete(void *ctx, const struct vsr_io_cqe *cqe)
{
    struct server *s = ctx;

    if (VSR_IO_OWNER(cqe->user_data) == OWNER_CONNECTIONS) {
        kv_connections_complete(&s->connections, cqe, now(s));
        return;
    }
    if (cqe->result == (int32_t)sizeof(s->signal)) {
        kv_log("got %s", strsignal((int)s->signal.ssi_signo));
        s->stopping = true;
    } else {
        fail(s, "can't read signals: %s", strerror(-cqe->result));
    }
}

static uint64_t hook_prepare(void *ctx, struct vsr_io_sqe *sqes,
                             uint32_t capacity, uint32_t *count)
{
    struct server *s = ctx;
    struct vsr_io_stats stats;

    vsr_io_get_stats(s->io, &stats);
    if (stats.waiting != s->engine_waiting) {
        s->engine_waiting = stats.waiting;
        kv_log(stats.waiting != 0 ? "the network or the ring waits: %s"
                                  : "the network and the ring go on: %s",
               strerror(stats.waiting));
    }
    if (!s->signal_armed && capacity > 0) {
        memset(&sqes[0], 0, sizeof(sqes[0]));
        sqes[0].opcode = VSR_IO_SQE_READ;
        sqes[0].fd = s->signal_fd;
        sqes[0].addr = &s->signal;
        sqes[0].length = sizeof(s->signal);
        sqes[0].user_data = VSR_IO_USER_DATA(OWNER_SIGNAL, 0);
        s->signal_armed = true;
        *count = 1;
    }
    return kv_connections_prepare(&s->connections, now(s), sqes, capacity,
                                  count);
}

static void hook_refused(void *ctx, const struct vsr_io_event *event,
                         int status)
{
    struct server *s = ctx;

    /* The event wasn't taken, so its data is ours again. */
    if (event->event.lease != 0) {
        release(s, event->event.lease);
    }
    fail(s, "the engine refused event %" PRIu32 ": %d", event->event.type,
         status);
}

/* -------------------------------------------------------------------------
 * Start
 * ---------------------------------------------------------------------- */

static bool allocate(const struct vsr_io_need *need,
                     struct vsr_io_region *region)
{
    size_t unit =
        need->alignment < sizeof(void *) ? sizeof(void *) : need->alignment;

    region->size = need->size;
    region->base = aligned_alloc(unit, (need->size + unit - 1) / unit * unit);
    if (region->base == NULL) {
        kv_log("failed: no memory");
    }
    return region->base != NULL;
}

/* For the calls that return an enum vsr_result or a negative errno. */
static bool started(const char *what, int rc)
{
    struct rlimit limit;

    if (rc == VSR_OK) {
        return true;
    }
    if (rc == -ENOMEM && getrlimit(RLIMIT_MEMLOCK, &limit) == 0) {
        kv_log("failed: %s: no more memory can be locked. RLIMIT_MEMLOCK "
               "(ulimit -l) is %" PRIu64
               " KiB, for all processes of this user together",
               what, (uint64_t)limit.rlim_cur / 1024);
    } else if (rc >= VSR_EBUSY) {
        /* Those results are also the numbers of EPERM, ENOENT and ESRCH. */
        kv_log("failed: %s: the options are wrong (%d)", what, rc);
    } else {
        kv_log("failed: %s: %s", what, strerror(-rc));
    }
    return false;
}

/* The signals come as bytes to read, on the ring like all else. */
static bool open_signals(struct server *s)
{
    sigset_t signals;

    (void)sigemptyset(&signals);
    (void)sigaddset(&signals, SIGTERM);
    (void)sigaddset(&signals, SIGINT);
    if (sigprocmask(SIG_BLOCK, &signals, NULL) != 0) {
        return started("signals", -errno);
    }
    s->signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);
    return started("signals", s->signal_fd < 0 ? -errno : 0);
}

/* The ring and its tables of files and buffers, which are the engine's alone:
 * the server's own records use plain descriptors and memory. Returns an exit
 * status. */
static int open_ring(struct server *s)
{
    struct vsr_io_uring_options options;
    struct vsr_io_need need;
    struct vsr_io_region memory;
    int rc;

    memset(&options, 0, sizeof(options));
    options.sq_entries = 64;
    options.cq_entries = 256;
    options.file_slots = FILE_SLOTS;
    options.buffer_regions = 2; /* The pool and the tail ring. */
    options.sqpoll_cpu = UINT32_MAX;
    if (!started("the ring", vsr_io_uring_layout(&options, &need)) ||
        !allocate(&need, &memory)) {
        return KV_FAILED;
    }
    s->ring_memory = memory.base;
    rc = vsr_io_uring_init(memory.base, memory.size, &options, &s->ring);
    if (rc == -ENOSYS || rc == -EPERM) {
        kv_log("failed: this machine can't make an io_uring: %s",
               strerror(-rc));
        return KV_NO_RING;
    }
    if (!started("the ring", rc) ||
        !started("the ring's files", s->ring.ops->register_files(
                                         s->ring.ctx, options.file_slots)) ||
        !started("the ring's buffers",
                 s->ring.ops->register_buffers(s->ring.ctx,
                                               options.buffer_regions))) {
        return KV_FAILED;
    }
    return KV_DONE;
}

static struct vsr_io_address peer_address(const struct sockaddr_in *address)
{
    struct vsr_io_address peer;

    memset(&peer, 0, sizeof(peer));
    peer.length = sizeof(*address);
    memcpy(&peer.sockaddr, address, sizeof(*address));
    return peer;
}

static bool open_engine(struct server *s)
{
    struct vsr_io_address own =
        peer_address(&s->options->peers[s->options->node - 1]);
    struct vsr_io_options options;
    struct vsr_io_layout layout;

    memset(&options, 0, sizeof(options));
    options.executor = s->ring;
    options.node = s->options->node;
    options.listen = &own;
    options.listen_count = 1;
    options.handshake = VSR_IO_HANDSHAKE_TRUSTED;
    options.limits.replicas = 1;
    options.limits.nodes = KV_NODES - 1;
    options.limits.authorizations = KV_NODES - 1;
    options.limits.links = LINKS;
    options.limits.link_queue = 16;
    options.limits.streams = STREAMS;
    options.limits.stream_window = STREAM_WINDOW;
    options.limits.events = EVENTS;
    options.limits.ops = 32;
    options.limits.batch = 32;
    options.limits.slabs = SLABS;
    options.limits.slab_bytes = SLAB_BYTES;
    options.limits.file_slots = FILE_SLOTS;
    options.limits.buffer_regions = 2;
    options.owner = OWNER_ENGINE;
    options.nodelay = 1;
    options.connect_backoff_ns = 20 * MILLISECOND;
    options.handshake_timeout_ns = 1000 * MILLISECOND;
    options.send_coalesce_bytes = 64 * KIB;
    options.zero_copy_bytes = 16 * KIB;
    options.stream_chunk_bytes = 16 * KIB;
    if (!started("the engine", vsr_io_layout(&options, &layout)) ||
        !allocate(&layout.metadata, &s->engine_memory) ||
        !allocate(&layout.payload, &s->pool_memory) ||
        !started("the engine's payload pool",
                 vsr_io_init(&options, &s->engine_memory, &s->pool_memory,
                             &s->io))) {
        return false;
    }
    for (uint32_t i = 1; i <= KV_NODES; ++i) {
        struct vsr_io_address peer = peer_address(&s->options->peers[i - 1]);

        if (i != s->options->node &&
            (!started("a peer's address", vsr_io_node_set(s->io, i, &peer)) ||
             !started("a peer", vsr_io_authorize(s->io, cluster, i, i)))) {
            return false;
        }
    }
    return true;
}

static bool attach(struct server *s)
{
    struct vsr_member members[KV_NODES];
    struct vsr_membership seed = {0, members, KV_NODES, (KV_NODES - 1) / 2};
    struct vsr_io_replica_options options;
    struct vsr_io_replica_layout layout;
    struct vsr_options *core = &options.core;
    struct vsr_limits *limits = &options.core.limits;
    struct vsr_io_store_options *store = &options.store;

    memset(members, 0, sizeof(members));
    for (uint32_t i = 0; i < KV_NODES; ++i) {
        members[i].id = i + 1;
        members[i].role = VSR_MEMBER_FULL;
    }
    memset(&options, 0, sizeof(options));
    options.path = s->options->directory;
    core->cluster = cluster;
    if (getrandom(&core->incarnation, sizeof(core->incarnation), 0) !=
        (ssize_t)sizeof(core->incarnation)) {
        return started("a random number", -errno);
    }
    core->replica = s->options->node;
    core->seed = &seed;
    core->start_mode = VSR_START_NEW;
    core->durability = VSR_REPLICATED;
    core->heartbeat_ns = 50 * MILLISECOND;
    core->view_timeout_ns = 1000 * MILLISECOND;
    core->retry_ns = 100 * MILLISECOND;
    core->transfer_timeout_ns = 2000 * MILLISECOND;
    core->checkpoint_interval = 0;

    limits->operations = 32;
    limits->input_leases = INPUT_LEASES;
    limits->pending_requests = KV_CONNECTIONS;
    limits->pending_reads = 1; /* None comes, but 0 is no limit. */
    limits->transfers = 2;
    limits->log_cache_entries = LOG_CACHE_ENTRIES;
    limits->client_cache_entries = 64;
    limits->batch_entries = BATCH_ENTRIES;
    limits->work_per_step = 64;
    limits->command_bytes = KV_COMMAND_BYTES;
    limits->result_bytes = KV_RESULT_BYTES;
    limits->manifest_bytes = MANIFEST_BYTES;
    limits->message_bytes = BATCH_ENTRIES * KV_COMMAND_BYTES + MANIFEST_BYTES;
    /* No lease pins more than the results of a batch, so that the leases are
     * the only bound. */
    limits->pinned_payload_bytes =
        (uint64_t)INPUT_LEASES * BATCH_ENTRIES * KV_RESULT_BYTES;

    store->block_bytes = 4096;
    store->segments = 2;
    store->max_segments = MAX_SEGMENTS;
    store->max_entries = MAX_ENTRIES;
    store->max_clients = MAX_CLIENTS;
    store->inflight_writes = 2;
    store->segment_bytes = SEGMENT_BYTES;
    store->write_behind_bytes = 64 * KIB;
    store->cache_bytes = 256 * KIB;
    store->direct_io = 1;
    store->sync_mode = VSR_IO_SYNC_FDATASYNC;

    if (!started("the replica",
                 vsr_io_replica_layout(s->io, &options, &layout)) ||
        !allocate(&layout.metadata, &s->replica_memory) ||
        !allocate(&layout.tail, &s->tail_memory) ||
        !started("the replica and its log's buffers",
                 vsr_io_attach(s->io, &options, &s->replica_memory,
                               &s->tail_memory, &s->replica))) {
        return false;
    }
    kv_log("started over %s, with %zu KiB of locked memory",
           s->options->directory,
           (s->pool_memory.size + s->tail_memory.size) / KIB);
    return true;
}

/* Returns an exit status. */
static int start(struct server *s)
{
    int status;

    if (!open_signals(s)) {
        return KV_FAILED;
    }
    status = open_ring(s);
    if (status != KV_DONE) {
        return status;
    }
    return started("the clients' address",
                   kv_connections_open(&s->connections, OWNER_CONNECTIONS,
                                       s->options->node,
                                       &s->options->clients)) &&
                   open_engine(s) && attach(s)
               ? KV_DONE
               : KV_FAILED;
}

/* -------------------------------------------------------------------------
 * The process
 * ---------------------------------------------------------------------- */

static void run(struct server *s)
{
    struct vsr_io_hooks hooks = {s, hook_complete, hook_step, hook_prepare,
                                 hook_refused};
    int rc = vsr_io_run(s->io, &hooks);

    if (rc == VSR_OK) {
        rc = vsr_io_deinit(s->io);
    }
    if (!started("the engine", rc)) {
        s->exit_status = KV_FAILED;
    }
}

int kv_serve(const struct kv_server_options *options)
{
    struct server *s = calloc(1, sizeof(*s));
    int status;

    log_node = options->node;
    if (s == NULL) {
        kv_log("failed: no memory");
        return KV_FAILED;
    }
    s->options = options;
    s->signal_fd = -1;
    s->connections.listener = -1;
    s->exit_status = start(s);
    if (s->exit_status == KV_DONE) {
        run(s);
    }
    /* The ring goes first: it cancels what is in flight, the server's own
     * records included, and lets go of the memory. */
    vsr_io_uring_deinit(&s->ring);
    kv_connections_close(&s->connections);
    if (s->signal_fd >= 0) {
        (void)close(s->signal_fd);
    }
    free(s->tail_memory.base);
    free(s->replica_memory.base);
    free(s->pool_memory.base);
    free(s->engine_memory.base);
    free(s->ring_memory);
    status = s->exit_status;
    free(s);
    if (status == KV_DONE) {
        kv_log("stopped");
    }
    return status;
}
