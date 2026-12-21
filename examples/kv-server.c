#define _GNU_SOURCE
#include "config.h"

#include "kv.h"

#include "kv-app.h"
#include "kv-connections.h"
#include "kv-ring.h"
#include "vsr-io.h"
#ifdef VSR_JEPSEN_PROGRESS_TRACE
#include "kv-progress.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif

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
#include <time.h>
#include <unistd.h>

/*
 * A node: one process, one thread, one ring, one engine and one replica.
 * The engine runs the protocol, peer network and log. It forwards the ops
 * only the application can do: APPLY commands, REPLY to clients, and RELEASE
 * loans. The server drives it with records over the same ring as its clients.
 */

#define MILLISECOND UINT64_C(1000000)
#define SECOND (1000 * MILLISECOND)

#define IO_BATCH 32u
#define IO_OPS 32u
#define CORE_OPS 32u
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

/* The outstanding core ops, a bootstrap install and STOP, with room for a
 * full poll's output before retrying the pending prefix. */
#define PRIORITY_EVENTS (CORE_OPS + 2 + IO_OPS)

struct server {
    const struct kv_server_options *options;
    int exit_status;

    /* The host's memory, each from aligned_alloc. */
    struct vsr_io_region engine_memory;
    struct vsr_io_region pool_memory;
    struct vsr_io_region replica_memory;
    struct vsr_io_region tail_memory;

    struct kv_ring *ring;
    struct vsr_io *io;
    struct vsr_io_replica *replica; /* NULL once detached. */

    int signal_fd;
    struct signalfd_siginfo signal;
    bool signal_armed;

    /* The stop, in order: each is set once. */
    bool stopping; /* STOP is to be submitted, or was. */
    bool stop_queued;
    bool stopped; /* Seen the core's STOPPED status. */

    /* Untaken events keep their loans. The next poll's COMPLETEs and STOP
     * must be offered even if the request queue is still blocked. */
    struct vsr_io_event priority[PRIORITY_EVENTS];
    uint32_t priority_count;
    struct vsr_io_event request_events[EVENTS];
    uint32_t request_count;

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

enum app_failure {
    APP_OK,
    APP_NO_RESULTS,
    APP_LOG_FULL,
    APP_UNKNOWN_OP,
    APP_BAD_STATUS,
    APP_SIGNAL_READ,
    APP_REFUSED_EVENT,
};

/* Values, not borrowed pointers to forwarded op data. A poll emits at most
 * one STATUS for our one replica; a signal read is single-shot. */
struct effects {
    bool signal_seen;
    uint32_t signal_number;
    bool status_changed;
    struct vsr_status status;
    struct vsr_io_store_status store;
    bool stopping;
    enum app_failure failure;
    uint64_t detail;
    int code;
};

/* Fail in the order of an ordinary STOP if the engine can still run. */
static void fail(struct server *s, struct effects *effects,
                 enum app_failure failure, uint64_t detail, int code)
{
    if (effects->failure == APP_OK) {
        effects->failure = failure;
        effects->detail = detail;
        effects->code = code;
    }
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

static struct vsr_io_event apply(struct server *s, const struct vsr_op *op,
                                 struct effects *effects)
{
    const struct vsr_apply *apply = op->data;
    uint32_t index = 0;
    struct results_loan *loan;

    /* The core reserves a lease for the results before it emits the op. */
    while (index < RESULTS_LOANS && s->results[index].held) {
        index++;
    }
    if (index == RESULTS_LOANS || apply->batch.count > BATCH_ENTRIES) {
        fail(s, effects, APP_NO_RESULTS, 0, 0);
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
                    struct vsr_io_event *event, struct effects *effects)
{
    const struct vsr_snapshot_task *task = op->data;

    switch (op->type) {
    case VSR_OP_RELEASE:
        release(s, op->arg);
        return false;
    case VSR_OP_APPLY:
        *event = apply(s, op, effects);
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
        fail(s, effects, APP_LOG_FULL, task->op, 0);
        *event = complete(s, op, VSR_IO_FAILED);
        return true;
    default:
        break;
    }
    fail(s, effects, APP_UNKNOWN_OP, op->type, 0);
    *event = complete(s, op, VSR_IO_FAILED);
    return op->id != 0;
}

static void note_status(struct server *s, const struct vsr_status *status,
                        struct effects *effects)
{
    effects->status_changed = true;
    effects->status = *status;
    vsr_io_replica_status(s->replica, NULL, &effects->store);
    if (status->state == VSR_STATE_FAILED && s->exit_status == KV_DONE) {
        fail(s, effects, APP_BAD_STATUS, 0, 0);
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

    /* Bound requests here and in the engine together. Connections alone don't
     * bound the queue: a retry frees the place of an attempt that may still
     * be in it. A reply or RELEASE proves the core saw that route. */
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
 * One iteration: all the inputs and outputs are records. No system calls.
 * ---------------------------------------------------------------------- */

static int dispatch(struct server *s, uint64_t now_ns,
                    const struct vsr_io_cqe *cqe, struct effects *effects)
{
    uint8_t owner = VSR_IO_OWNER(cqe->user_data);

    if (owner == OWNER_ENGINE) {
        return vsr_io_complete(s->io, cqe, 1);
    }
    /* Unlike the engine, kv arms only single-shot records. The final CQE
     * relinquishes their buffers and, for ACCEPT, passes ownership of an fd. */
    if ((cqe->flags & VSR_IO_CQE_MORE) != 0) {
        return VSR_EINVAL;
    }
    if (owner == OWNER_CONNECTIONS) {
        kv_connections_complete(&s->connections, cqe, now_ns);
        return VSR_OK;
    }
    if (cqe->user_data != VSR_IO_USER_DATA(OWNER_SIGNAL, 0) ||
        !s->signal_armed) {
        return VSR_EINVAL;
    }
    s->signal_armed = false;
    if (s->stopping && cqe->result == -ECANCELED) {
        return VSR_OK;
    }
    if (cqe->result == (int32_t)sizeof(s->signal)) {
        effects->signal_seen = true;
        effects->signal_number = s->signal.ssi_signo;
        s->stopping = true;
    } else {
        int error = cqe->result < 0 ? -cqe->result : EIO;

        fail(s, effects, APP_SIGNAL_READ, 0, error);
    }
    return VSR_OK;
}

/* The engine takes a prefix. Keep the rest, except for a permanent refusal
 * whose data the engine never borrowed. Report progress only on a take or a
 * drop: a blocked prefix alone doesn't justify polling with no new inputs. */
static bool submit(struct server *s, struct vsr_io_event *events,
                   uint32_t *count, struct effects *effects)
{
    uint32_t taken = 0;
    int rc;

    if (*count == 0) {
        return false;
    }
    rc = vsr_io_submit(s->io, events, *count, &taken);
    if (rc != VSR_OK && rc != VSR_AGAIN) {
        const struct vsr_event *refused = &events[taken].event;

        if (refused->lease != 0) {
            release(s, refused->lease);
        }
        fail(s, effects, APP_REFUSED_EVENT, refused->type, rc);
        taken++;
    }
    if (taken != 0) {
        *count -= taken;
        memmove(events, events + taken, (size_t)*count * sizeof(*events));
    }
    return taken != 0;
}

static void prepare_app(struct server *s, uint64_t now_ns,
                        struct vsr_io_sqe sqes[IO_BATCH], uint32_t *count,
                        uint64_t *deadline)
{
    uint64_t app_deadline;

    if (!s->signal_armed) {
        if (*count == IO_BATCH) {
            *deadline = now_ns;
            return;
        }
        sqes[(*count)++] = (struct vsr_io_sqe){
            .opcode = VSR_IO_SQE_READ,
            .fd = s->signal_fd,
            .addr = &s->signal,
            .length = sizeof(s->signal),
            .user_data = VSR_IO_USER_DATA(OWNER_SIGNAL, 0),
        };
        s->signal_armed = true;
    }
    app_deadline =
        kv_connections_prepare(&s->connections, now_ns, sqes, IO_BATCH, count);
    if (app_deadline < *deadline) {
        *deadline = app_deadline;
    }
}

struct iteration {
    struct vsr_io_sqe sqes[IO_BATCH];
    uint32_t count;
    uint64_t deadline;
    bool prepared;
    struct effects effects;
};

static int iterate(struct server *s, uint64_t now_ns,
                   const struct vsr_io_cqe *cqes, uint32_t reaped,
                   uint32_t room, struct iteration *out)
{
    struct vsr_io_op ops[IO_OPS];
    struct effects *effects = &out->effects;
    uint32_t count, flags;
    bool progress;
    int rc;

    out->count = 0;
    out->deadline = now_ns;
    out->prepared = false;
    *effects = (struct effects){0};
    for (uint32_t i = 0; i < reaped; ++i) {
        rc = dispatch(s, now_ns, &cqes[i], effects);
        if (rc != VSR_OK) {
            return rc;
        }
    }
    rc = vsr_io_poll(s->io, now_ns, ops, IO_OPS, &count, &flags);
    if (rc != VSR_OK) {
        return rc;
    }
    /* Consume the entire poll before the next engine call can invalidate an
     * op. Only the completed effects and our own loan pointers survive it. */
    for (uint32_t i = 0; i < count; ++i) {
        struct vsr_io_event event;

        switch (ops[i].kind) {
        case VSR_IO_OP_STATUS:
            note_status(s, ops[i].op.data, effects);
            continue;
        case VSR_IO_OP_CORE:
            if (!execute(s, &ops[i].op, &event, effects)) {
                continue;
            }
            break;
        case VSR_IO_OP_STREAM_SERVE:
            /* A peer can ask for a user stream, but kv serves none. */
            event = (struct vsr_io_event){
                .kind = VSR_IO_EVENT_COMPLETE,
                .event = {.id = ops[i].op.id, .status = VSR_IO_FAILED},
            };
            break;
        case VSR_IO_OP_STREAM_END:
            continue; /* No caller streams to account for. */
        default:
            /* Trusted handshakes, configured peers, no outgoing streams. */
            return VSR_EINVAL;
        }
        if (s->priority_count == PRIORITY_EVENTS) {
            return VSR_ELIMIT;
        }
        s->priority[s->priority_count++] = event;
    }
    if (s->stopping && !s->stop_queued && !s->stopped) {
        if (s->priority_count == PRIORITY_EVENTS) {
            return VSR_ELIMIT;
        }
        s->priority[s->priority_count++] =
            core_event(s, VSR_EVENT_STOP, 0, NULL, 0);
        s->stop_queued = true;
        effects->stopping = true;
    }
    progress = submit(s, s->priority, &s->priority_count, effects);
    if (!s->stopping && s->priority_count == 0) {
        while (s->request_count < EVENTS &&
               take_request(s, &s->request_events[s->request_count])) {
            s->request_count++;
        }
        progress |= submit(s, s->request_events, &s->request_count, effects);
    }
    if (s->stopping) {
        s->connections.closing = true;
        /* Never give STOP new requests to reject. These aren't in the engine;
         * loans for requests it took still wait for RELEASE. */
        while (s->request_count != 0) {
            release(s, s->request_events[--s->request_count].event.lease);
        }
    }
    if ((flags & VSR_IO_POLL_MORE) != 0 || progress || room < IO_BATCH) {
        return VSR_OK; /* More polling or submission needed before prepare. */
    }
    rc = vsr_io_prepare(s->io, now_ns, out->sqes, IO_BATCH, &out->count,
                        &out->deadline);
    out->prepared = rc == VSR_OK;
    if (out->prepared && !s->stopping) {
        prepare_app(s, now_ns, out->sqes, &out->count, &out->deadline);
    }
    return rc;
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

static bool system_ok(const char *what, int rc)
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
    } else {
        kv_log("failed: %s: %s", what, strerror(-rc));
    }
    return false;
}

static bool options_ok(const char *what, int rc)
{
    if (rc != VSR_OK) {
        kv_log("failed: %s: the options are wrong (%d)", what, rc);
    }
    return rc == VSR_OK;
}

/* Only init and attach can have either vocabulary. These three VSR results
 * also have the numbers of EPERM, ENOENT and ESRCH. Don't guess which. */
static bool registered(const char *what, int rc)
{
    if (rc < VSR_OK && rc >= VSR_EBUSY) {
        kv_log("failed: %s: the options are wrong or registration failed "
               "(%d: %s)",
               what, rc, strerror(-rc));
        return false;
    }
    return system_ok(what, rc);
}

/* The signals come as bytes to read, on the ring like all else. */
static bool open_signals(struct server *s)
{
    sigset_t signals;

    (void)sigemptyset(&signals);
    (void)sigaddset(&signals, SIGTERM);
    (void)sigaddset(&signals, SIGINT);
    if (sigprocmask(SIG_BLOCK, &signals, NULL) != 0) {
        return system_ok("signals", -errno);
    }
    s->signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);
    return system_ok("signals", s->signal_fd < 0 ? -errno : 0);
}

/* The ring and its tables of files and buffers, which are the engine's alone:
 * the server's own records use plain descriptors and memory. Returns an exit
 * status. */
static int open_ring(struct server *s)
{
    bool no_ring;
    int rc = kv_ring_open(&s->ring, FILE_SLOTS, 2, &no_ring);

    if (no_ring) {
        kv_log("failed: this machine can't make an io_uring: %s",
               strerror(-rc));
        return KV_NO_RING;
    }
    return system_ok("the ring", rc) ? KV_DONE : KV_FAILED;
}

static struct vsr_io_address peer_address(const struct sockaddr_in *address)
{
    struct vsr_io_address peer;

    memset(&peer, 0, sizeof(peer));
    peer.length = sizeof(*address);
    memcpy(&peer.sockaddr, address, sizeof(*address));
    return peer;
}

static bool seed_engine(struct vsr_io_options *options)
{
    unsigned char *at = (unsigned char *)options->seed;
    size_t left = sizeof(options->seed);

    while (left != 0) {
        ssize_t n = getrandom(at, left, 0);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return system_ok("the engine's seed", n == 0 ? -EIO : -errno);
        }
        at += n;
        left -= (size_t)n;
    }
    return true;
}

static bool open_engine(struct server *s)
{
    struct vsr_io_address own =
        peer_address(&s->options->peers[s->options->node - 1]);
    struct vsr_io_options options;
    struct vsr_io_layout layout;

    memset(&options, 0, sizeof(options));
    options.registrar = kv_ring_registrar(s->ring);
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
    options.limits.ops = IO_OPS;
    options.limits.batch = IO_BATCH;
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
    if (!options_ok("the engine", vsr_io_layout(&options, &layout)) ||
        !allocate(&layout.metadata, &s->engine_memory) ||
        !allocate(&layout.payload, &s->pool_memory) || !seed_engine(&options) ||
        !registered("the engine's payload pool",
                    vsr_io_init(&options, &s->engine_memory, &s->pool_memory,
                                &s->io))) {
        return false;
    }
    for (uint32_t i = 1; i <= KV_NODES; ++i) {
        struct vsr_io_address peer = peer_address(&s->options->peers[i - 1]);

        if (i != s->options->node &&
            (!options_ok("a peer's address",
                         vsr_io_node_set(s->io, i, &peer)) ||
             !options_ok("a peer", vsr_io_authorize(s->io, cluster, i, i)))) {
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
    ssize_t random_bytes =
        getrandom(&core->incarnation, sizeof(core->incarnation), 0);
    if (random_bytes != (ssize_t)sizeof(core->incarnation)) {
        return system_ok("a random number", random_bytes < 0 ? -errno : -EIO);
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

    limits->operations = CORE_OPS;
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

    if (!options_ok("the replica",
                    vsr_io_replica_layout(s->io, &options, &layout)) ||
        !allocate(&layout.metadata, &s->replica_memory) ||
        !allocate(&layout.tail, &s->tail_memory) ||
        !registered("the replica and its log's buffers",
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
    return system_ok("the clients' address",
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

static void flush(struct server *s, const struct effects *effects)
{
    if (effects->signal_seen) {
        kv_log("got %s", strsignal((int)effects->signal_number));
    }
    if (effects->status_changed) {
        const struct vsr_status *status = &effects->status;

        kv_log("%s, view %" PRIu64 ", primary %" PRIu64 ", committed %" PRIu64,
               state_name(status->state), status->view, status->primary,
               status->committed);
        log_waiting(status->waiting, effects->store.waiting);
    }
    switch (effects->failure) {
    case APP_OK:
        break;
    case APP_NO_RESULTS:
        kv_log("failed: an APPLY without a place for its results");
        break;
    case APP_LOG_FULL:
        kv_log("failed: the log is full, after %" PRIu64
               " operations, and this service takes no snapshots",
               effects->detail);
        break;
    case APP_UNKNOWN_OP:
        kv_log("failed: this service doesn't support operation %" PRIu64
               " of the core",
               effects->detail);
        break;
    case APP_BAD_STATUS:
        if (effects->store.refused == VSR_IO_STORE_REFUSED_USED) {
            kv_log("failed: %s isn't empty: a node ran there",
                   s->options->directory);
        } else if (effects->store.error != 0) {
            kv_log("failed: the log in %s: %s", s->options->directory,
                   strerror(-effects->store.error));
        } else {
            kv_log("failed: the replica: %s",
                   failure_name(effects->status.failure.code));
        }
        break;
    case APP_SIGNAL_READ:
        kv_log("failed: can't read signals: %s", strerror(effects->code));
        break;
    case APP_REFUSED_EVENT:
        kv_log("failed: the engine refused event %" PRIu64 ": %d",
               effects->detail, effects->code);
        break;
    }
    if (effects->stopping) {
        kv_log("stopping");
    }
    kv_connections_flush(&s->connections);
}

/* On an unprovable teardown leave all potentially live targets alone. The
 * process goes away, not just the ring fd, whose close isn't synchronous. */
static _Noreturn void fatal_errno(const char *what, int rc)
{
    kv_log("failed: %s: %s (errno %d)", what, strerror(-rc), -rc);
    (void)fflush(stderr);
    _Exit(KV_FAILED);
}

static _Noreturn void fatal_result(const char *what, int rc)
{
    kv_log("failed: %s (VSR result %d)", what, rc);
    (void)fflush(stderr);
    _Exit(KV_FAILED);
}

static uint64_t monotonic(void)
{
    struct timespec time;

    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
        fatal_errno("the monotonic clock", -errno);
    }
    return (uint64_t)time.tv_sec * SECOND + (uint64_t)time.tv_nsec;
}

static void enter_ring(struct server *s, uint64_t deadline)
{
    int rc = kv_ring_enter(s->ring, deadline);

    if (rc < 0) {
        fatal_errno("entering the ring", rc);
    }
}

static void submit_pause(void)
{
    const struct timespec pause = {.tv_nsec = (long)MILLISECOND};

    (void)nanosleep(&pause, NULL);
}

static uint32_t wait_for_ring(struct server *s, uint64_t deadline,
                              uint32_t sq_capacity,
                              struct vsr_io_cqe cqes[IO_BATCH])
{
    for (;;) {
        uint32_t room = kv_ring_room(s->ring);
        uint32_t reaped;

        enter_ring(s, deadline);
        reaped = kv_ring_reap(s->ring, cqes, IO_BATCH);
        if (room == sq_capacity || reaped != 0 ||
            kv_ring_room(s->ring) > room) {
            return reaped;
        }
        /* Nothing submitted or reaped: retry the same mapped entries. Don't
         * poll the application again, or wait on an unsubmitted entry. */
        submit_pause();
    }
}

static void close_engine(struct server *s)
{
    int rc = vsr_io_close(s->io);

    if (rc != VSR_OK) {
        fatal_result("the engine can't be closed", rc);
    }
}

/* Detach can register memory and requires a drained store and no forwarded
 * op naming this replica. A busy detach leaves everything for the next turn. */
static bool detach_stopped(struct server *s)
{
    struct vsr *core;
    int rc;

    if (!s->stopped || s->replica == NULL) {
        return false;
    }
    core = vsr_io_replica_core(s->replica);
    rc = vsr_io_detach(s->replica);
    if (rc == VSR_EBUSY) {
        return false;
    }
    if (rc == VSR_OK) {
        rc = vsr_deinit(core);
    }
    if (rc != VSR_OK) {
        fatal_result("a stopped replica can't be detached", rc);
    }
    s->replica = NULL;
    close_engine(s);
    return true;
}

static struct vsr_io_stats engine_stats(struct server *s)
{
    struct vsr_io_stats stats;

    vsr_io_get_stats(s->io, &stats);
    if (stats.failure != 0) {
        fatal_errno("the engine's ring", stats.failure);
    }
    if (stats.waiting != s->engine_waiting) {
        s->engine_waiting = stats.waiting;
        kv_log(stats.waiting != 0 ? "the network or the ring waits: %s"
                                  : "the network and the ring go on: %s",
               strerror(stats.waiting));
    }
    return stats;
}

#ifdef VSR_JEPSEN_PROGRESS_TRACE
static bool progress_time(uint64_t *ns)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0)
        return false;
    *ns = (uint64_t)time.tv_sec * SECOND + (uint64_t)time.tv_nsec;
    return true;
}

static void progress_close(struct kv_progress *p, const uint64_t *time)
{
    if (p->file != NULL) {
        bool ok = time != NULL && kv_progress_end(p, *time);
        if (fclose(p->file) != 0 || !ok)
            kv_log("progress.log: incomplete trace");
        p->file = NULL;
    }
}

static void *aggregate_gate(void)
{
    const char *path = getenv("VSR_JEPSEN_AGGREGATE_GATE");
    if (path == NULL || *path == '\0')
        return MAP_FAILED;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return MAP_FAILED;
    struct stat status;
    void *gate = MAP_FAILED;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        status.st_size == VSR_JEPSEN_GATE_BYTES)
        gate = mmap(NULL, VSR_JEPSEN_GATE_BYTES, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return gate;
}

static unsigned aggregate_gates(const volatile unsigned char *gate)
{
    /* On Linux a write to the file updates the shared page. Each byte is
     * independent and only ever rises. Clock bounds cover a racing read. */
    unsigned mask = 0;
    for (unsigned i = 0; i < VSR_JEPSEN_GATE_BYTES; i++)
        if (gate[i] != 0)
            mask |= 1u << i;
    return mask;
}

static struct vsr_jepsen_turn *progress_open(struct kv_progress *p,
                                             uint32_t node, uint64_t *start)
{
    const char *enabled = getenv("VSR_JEPSEN_PROGRESS_TRACE");
    if (enabled == NULL || strcmp(enabled, "1") != 0)
        return NULL;
    struct vsr_jepsen_turn *turn = malloc(sizeof(*turn));
    if (turn != NULL && progress_time(start)) {
        p->file = fopen("progress.log", "wx");
        if (p->file != NULL && kv_progress_begin(p->file, node, *start)) {
            turn->aggregate = NULL;
            return turn;
        }
    }
    progress_close(p, NULL);
    free(turn);
    kv_log("progress.log: cannot start trace");
    return NULL;
}
#endif

static void run(struct server *s)
{
    const uint32_t sq_capacity = kv_ring_room(s->ring); /* Nothing published. */
    struct vsr_io_cqe cqes[IO_BATCH];
    uint32_t reaped = 0;
#ifdef VSR_JEPSEN_PROGRESS_TRACE
    struct kv_progress progress = {0};
    struct kv_aggregate aggregate = {0};
    uint64_t trace_start;
    struct vsr_jepsen_turn *observed =
        progress_open(&progress, s->options->node, &trace_start);
    void *gate = observed == NULL ? MAP_FAILED : aggregate_gate();
    FILE *aggregate_file =
        gate == MAP_FAILED ? NULL : fopen("view-aggregate", "wx");
    if (aggregate_file != NULL) {
        kv_aggregate_begin(&aggregate, trace_start);
        observed->aggregate = &aggregate.observed;
    }
#endif

    for (;;) {
        struct iteration turn;
        uint64_t now_ns = monotonic();
        uint32_t room = kv_ring_room(s->ring);
#ifdef VSR_JEPSEN_PROGRESS_TRACE
        if (observed != NULL &&
            (progress.file != NULL || aggregate_file != NULL)) {
            observed->count = 0;
            observed->dropped = 0;
            if (aggregate_file != NULL)
                kv_aggregate_before(&aggregate, now_ns, aggregate_gates(gate));
            vsr_jepsen_turn = observed;
        }
#endif
        int rc = iterate(s, now_ns, cqes, reaped, room, &turn);
#ifdef VSR_JEPSEN_PROGRESS_TRACE
        /* Dispatch can decode before poll's own clock update, so bracket
         * the whole iteration independently of engine time. */
        vsr_jepsen_turn = NULL;
        bool log_turn = progress.file != NULL &&
                        (observed->count != 0 || observed->dropped != 0);
        if (log_turn || aggregate_file != NULL) {
            uint64_t after;
            if (progress_time(&after)) {
                if (aggregate_file != NULL)
                    kv_aggregate_after(&aggregate, now_ns, after);
                if (log_turn &&
                    !kv_progress_turn(&progress, now_ns, after, observed))
                    progress_close(&progress, NULL);
            } else {
                progress_close(&progress, NULL);
                aggregate.observed.invalid = true;
            }
        }
#endif

        flush(s, &turn.effects);
        if (rc != VSR_OK) {
            fatal_result("the engine iteration failed", rc);
        }
        struct vsr_io_stats stats = engine_stats(s);
        if (turn.count != 0) {
            kv_ring_publish(s->ring, turn.sqes, turn.count);
        }
        if (detach_stopped(s) || stats.closed) {
            /* Detach and close can schedule more records. Once closed, still
             * submit any final published records before cancelling app I/O. */
            turn.deadline = now_ns;
        }
        if (stats.closed && turn.prepared && turn.count == 0 &&
            room == sq_capacity) {
#ifdef VSR_JEPSEN_PROGRESS_TRACE
            if (progress.file != NULL || aggregate_file != NULL) {
                uint64_t end;
                bool timed = progress_time(&end);
                progress_close(&progress, timed ? &end : NULL);
                if (aggregate_file != NULL) {
                    bool ok =
                        timed && kv_aggregate_write(aggregate_file, &aggregate,
                                                    s->options->node, end);
                    if (fclose(aggregate_file) != 0 || !ok)
                        kv_log("view-aggregate: incomplete observation");
                }
            }
            if (gate != MAP_FAILED)
                munmap(gate, VSR_JEPSEN_GATE_BYTES);
            free(observed);
#endif
            return;
        }
        reaped = wait_for_ring(s, turn.deadline, sq_capacity, cqes);
    }
}

static bool app_pending(const struct server *s)
{
    if (s->signal_armed || s->connections.accepting) {
        return true;
    }
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        if (s->connections.places[i].in_flight) {
            return true;
        }
    }
    return false;
}

/* Engine close proves its tracked work is over; the SQ is consumed. For the
 * app, only the terminal CQEs prove quiescence. Dispatch even an ACCEPT that
 * succeeded during cancellation, so teardown owns the new descriptor. */
static void drain_app(struct server *s)
{
    struct vsr_io_cqe cqes[IO_BATCH];
    uint64_t deadline = monotonic() + SECOND;
    bool cancelled = false;

    for (;;) {
        uint32_t reaped = kv_ring_reap(s->ring, cqes, IO_BATCH);
        uint64_t now_ns = monotonic();
        struct effects effects = {0};

        if (reaped != 0) {
            for (uint32_t i = 0; i < reaped; ++i) {
                int rc = dispatch(s, now_ns, &cqes[i], &effects);

                if (rc != VSR_OK) {
                    fatal_result("draining ring completions", rc);
                }
            }
            flush(s, &effects);
            (void)engine_stats(s);
            continue;
        }
        if (cancelled && !app_pending(s)) {
            return;
        }
        if (now_ns >= deadline) {
            fatal_errno("draining the ring", -ETIME);
        }
        if (!cancelled) {
            int rc = kv_ring_cancel(s->ring);

            if (rc != 0 && rc != -EBUSY) {
                fatal_errno("cancelling the ring", rc);
            }
            cancelled = rc == 0;
            /* Flush deferred task work/CQ overflow without waiting. Then
             * reap before checking for app records that still need a wait. */
            enter_ring(s, now_ns);
            if (!cancelled) {
                submit_pause();
            }
        } else {
            enter_ring(s, deadline);
        }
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
        drain_app(s);
    } else if (s->io != NULL) {
        /* No replica was attached and nothing was prepared. There are only
         * registrations to unwind. The ring must outlive the registrar. */
        close_engine(s);
        if (!engine_stats(s).closed) {
            fatal_result("the unused engine isn't closed", VSR_EBUSY);
        }
    }
    if (s->io != NULL &&
        !system_ok("releasing the engine's buffers", vsr_io_deinit(s->io))) {
        s->exit_status = KV_FAILED;
    }
    kv_ring_close(s->ring);
    kv_connections_close(&s->connections);
    if (s->signal_fd >= 0) {
        (void)close(s->signal_fd);
    }
    free(s->tail_memory.base);
    free(s->replica_memory.base);
    free(s->pool_memory.base);
    free(s->engine_memory.base);
    status = s->exit_status;
    free(s);
    if (status == KV_DONE) {
        kv_log("stopped");
    }
    return status;
}
