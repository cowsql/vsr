#include "config.h"

#include "io/engine.h"
#include "lib/check.h"
#include "lib/pure_executor.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <errno.h>
#include <inttypes.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The engine (src/io/loop.c, src/io/replica.c): the public loop, the
 * replica life cycle and the op routing, driven through vsr-io.h over the
 * simulated executor of vsr-sim.h, each node's executor wrapped so a test
 * can fail a registration, count provisions and keep the completions it
 * reaped for replays. Every node runs one engine; a test attaches real
 * cores (vsr_init) with real stores, and an in-test caller per replica
 * (struct app) plays the application: it completes APPLY, READ_READY,
 * REPLY and the snapshot ops, keeps the leases of its events until their
 * RELEASE and records STATUS. The routing tests call the routing seam
 * vsr_io_engine_route with crafted ops on a replica whose core is never
 * stepped. Between each engine and that wrapper, tests/lib/pure_executor
 * is armed around every primitive, module poll and node call
 * (decisions/pure-engine-primitives); test_purity checks the guard itself.
 *
 * Covered: routing of every core op kind, LOADs before STOREs in one
 * update, the lease life cycle and stale RELEASEs, attach and detach
 * errors and while busy, the pool's rule at attach and the leases' share
 * following attach and detach (decisions/lease-slabs), every public function's refusals, submit
 * statuses and queue order, the admission a REQUEST the core refuses gives
 * back, passes on or leaves alone, STATUS emission, of an open that waits
 * and a STOP meanwhile too, and poll flags, the INSTALL of a recovered
 * checkpoint before its row, a three-replica group committing,
 * capture and fetch, streams and their timers, prepare's order, capacity
 * and deadline, a close that finds a stream dialing, stale and duplicate
 * completions, EXTERNAL handshakes, vsr_io_run, redials, a view change
 * and a replicated replica's interval flush. tests/unit/engine_tables
 * covers the metadata layout, the reserves and the minimum-slab
 * boundaries.
 *
 * Harness:
 *   world_open(nodes, seed)        the simulated world
 *   node_open(i) / close_node(n)   an engine on node i (i + 1 is its id)
 *   app_attach(n, r, cluster, id, members, mode)  replica r of node n
 *   iterate(n)                     one loop iteration, as vsr-io.h lists it
 *   run_until(pred, ctx, rounds)   iterate ready nodes and advance
 *   run_for(ns)                    the same for a stretch of virtual time
 *   submit_request(app, client, n) a COMMAND under a caller lease
 *   pump(n)                        an iteration without core steps (the
 *                                  routing tests)
 *   group_open(nodes, cluster)     a replicated group, one node each
 * VSR_ENGINE_TEST=name runs one test; VSR_ENGINE_TRACE=1 prints the
 * simulation's trace and every iteration.
 */

#define NODES 3u
#define PAGE 4096u
#define SLAB_BYTES (4u * PAGE)
#define SLABS 128u /* The rule for two replicas is 97: decisions/lease-slabs. */
#define REPLICAS 2u
#define OWNER 0x5Au
#define APP_OWNER 0x33u
#define FILE_SLOT_BASE 8u
#define FILE_SLOTS 32u
#define REGION_BASE 2u
#define BUFFER_REGIONS (1u + REPLICAS)
#define GROUP 1u
#define BATCH 64u
#define OPS 32u
#define EVENTS 16u
#define LINKS 6u
#define STREAMS 2u
#define WINDOW 2u
#define BLOCK 512u
#define PORT 7000u
#define CQES 256u
#define ENGINE_BYTES (1u << 20)
#define REPLICA_BYTES (6u << 20)
#define TAIL_BYTES (1u << 20)
#define LEASES 96u
#define PENDING 128u
#define LOG_CQES 4096u
#define MS UINT64_C(1000000)

/* operations, input_leases, pending_requests, pending_reads, transfers,
 * log_cache_entries, client_cache_entries, batch_entries, work_per_step,
 * command_bytes, result_bytes, manifest_bytes, message_bytes,
 * pinned_payload_bytes. */
static const struct vsr_limits core_limits = {32, 16, 8,   4,  2,  32,   16,
                                              4,  64, 256, 64, 64, 4096, 65536};

static _Alignas(4096) unsigned char engine_memory[NODES][ENGINE_BYTES];
static _Alignas(4096) unsigned char payload_memory[NODES][SLABS * SLAB_BYTES];
static _Alignas(
    4096) unsigned char replica_memory[NODES][REPLICAS][REPLICA_BYTES];
static _Alignas(4096) unsigned char tail_memory[NODES][REPLICAS][TAIL_BYTES];

/* -------------------------------------------------------------------------
 * The caller of one replica
 * ---------------------------------------------------------------------- */

/* A caller lease and the graph it covers, kept until the RELEASE op. */
struct lease_slot {
    uint64_t id; /* 0: free. */
    struct vsr_request request;
    struct vsr_blob blob;
    struct vsr_span span;
    unsigned char bytes[16];
    struct vsr_applied applied;
    struct vsr_value values[8];
    struct vsr_checkpoint checkpoint;
};

struct app {
    struct node *node;
    struct vsr_io_replica *replica;
    uint32_t index;
    bool attached;
    struct vsr_membership seed;
    struct vsr_member members[3];
    struct vsr_io_replica_options options;
    char path[48]; /* "c<u64>-r<u64>" fits. */
    struct lease_slot leases[LEASES];
    uint64_t next_route;
    /* Observations. */
    uint32_t statuses;
    struct vsr_status status;
    uint64_t replies;
    uint64_t replies_ok;
    uint64_t replies_executed;
    uint32_t last_reply_status;
    uint64_t applies;
    uint64_t applied_entries;
    uint64_t releases;
    uint64_t captures;
    uint64_t snapshot_ops;
    uint64_t installs;
    uint32_t after_install; /* Type of the first op after one, +1; 0 none. */
    uint64_t read_ready;
    /* Behaviour. */
    bool hold_apply;     /* Keep APPLY completions back. */
    uint64_t held_apply; /* Its op id, 0 none. */
    const struct vsr_apply *held_data;
    bool hold_install;       /* Keep INSTALL completions back. */
    uint64_t held_install;   /* Its op id, 0 none. */
    struct vsr_op installed; /* The last INSTALL, its task... */
    struct vsr_snapshot_task task;
    struct vsr_id task_id; /* ...and the id of the task's checkpoint. */
};

/* -------------------------------------------------------------------------
 * The executor wrapper
 * ---------------------------------------------------------------------- */

/* A submit_and_wait as vsr_io_run's tests see it. */
struct wrap_call {
    uint32_t count;
    uint32_t want;
    uint64_t now; /* The executor's clock at the call. */
    uint64_t deadline;
    uint32_t prepares; /* The prepare hook's calls before this one. */
    int32_t waiting;   /* vsr_io_stats.waiting at the call. */
    int rc;
    uint32_t taken;
};

#define WRAP_CALLS 16u

struct wrap {
    struct vsr_io_executor inner;
    int fail_update_buffer; /* The next update_buffer returns it. */
    /* Calls with records return fail_submit while fail_calls counts them
     * down, each after taking fail_take records, rounded up to a chain's
     * end, with every PROVIDE when it takes any (include/vsr-io.h). */
    int fail_submit;
    uint32_t fail_calls;
    uint32_t fail_take;
    /* vsr_io_run's calls from the fault's arming on, and the batches of
     * the first refused call and of the first call with records after the
     * last refusal. */
    struct wrap_call calls[WRAP_CALLS];
    uint32_t calls_count;
    struct vsr_io_sqe refused[BATCH];
    uint32_t refused_count;
    struct vsr_io_sqe offered[BATCH];
    uint32_t offered_count;
    bool tracing;
    bool offering;     /* A refusal waits for its offered batch. */
    uint32_t prepares; /* The prepare hook's calls, which it counts. */
    uint32_t provides;
    uint32_t provided;
    uint32_t submits;
    uint32_t buffer_updates; /* update_buffer calls, registrations or not. */
    bool logging;
    struct vsr_io_cqe log[LOG_CQES];
    uint32_t log_count;
    bool ordered;           /* One replica: its store's records come first. */
    uint32_t joined;        /* Batches seen with snapshot records after them. */
    uint32_t clients_opens; /* OPENATs of a clients file. */
    uint32_t changes;       /* Records that write, name or flush a file. */
};

struct node {
    uint32_t index;
    bool open;
    bool registered;
    struct vsr_io *io;
    struct wrap wrap;
    struct pure_executor pure; /* Between the engine and the wrapper. */
    struct vsr_io_executor ex;
    struct app apps[REPLICAS];
    /* Events waiting for the next submit. */
    struct vsr_io_event pending[PENDING];
    uint32_t pending_count;
    /* Forwarded ops of the last iteration, for tests that look at them. */
    struct vsr_io_op seen[PENDING];
    uint32_t seen_count;
    uint32_t hold_ops; /* Poll with capacity 0 while set. */
    /* Rails. */
    uint64_t stream_ends;
    int32_t stream_end_status;
    uint64_t stream_end_bytes;
    uint64_t stream_serves;
    uint64_t stream_data;
    uint64_t stream_data_bytes;
    uint64_t stream_written;
    uint64_t served_handle;
    uint64_t external_peer; /* EXTERNAL: the node an inbound link is. */
    bool hold_serve;        /* Leave STREAM_SERVE unanswered... */
    uint64_t held_serve;    /* ...this one. */
    bool hold_data;         /* Keep STREAM_DATA completions back. */
    uint64_t held_data[PENDING];
    uint32_t held_data_count;
    uint64_t handshakes;
    uint64_t links_wanted;
    struct vsr_io_handshake_done handshake_done;
};

struct world {
    struct vsr_sim *sim;
    uint32_t nodes;
    struct node node[NODES];
    uint64_t incarnation;
    uint32_t durability;     /* Of the replicas attached next. */
    uint32_t max_clients;    /* Theirs, 0 for store_options' own. */
    uint64_t batch_delay_ns; /* Theirs. */
};

static struct world world;

/* A call into the engine with the purity guard armed
 * (decisions/pure-engine-primitives): an executor call from anything it reaches
 * aborts the test, naming the call. Used for the four primitives, the routing
 * seam, the modules' polls the routing tests drive, vsr_io_close and the node
 * calls. */
static void pure_begin(struct node *n)
{
    pure_executor_arm(&n->pure);
}

/* Evaluated after the call (its argument), which the comma operator in
 * PURE sequences after pure_begin. */
static int pure_end(struct node *n, int result)
{
    pure_executor_disarm(&n->pure);
    return result;
}

#define PURE(node, call) (pure_begin(node), pure_end((node), (call)))
#define PURE_VOID(node, call)                                                  \
    do {                                                                       \
        pure_executor_arm(&(node)->pure);                                      \
        call;                                                                  \
        pure_executor_disarm(&(node)->pure);                                   \
    } while (0)

static uint64_t wrap_now(void *ctx)
{
    struct wrap *w = ctx;

    return w->inner.ops->now(w->inner.ctx);
}

static void wrap_random(void *ctx, void *bytes, size_t size)
{
    struct wrap *w = ctx;

    w->inner.ops->random(w->inner.ctx, bytes, size);
}

static uint8_t slot_kind(uint64_t user_data)
{
    return (uint8_t)(user_data >> 48);
}

/* Within a batch no record of the store follows one of the snapshot
 * module. */
static void check_order(struct wrap *w, const struct vsr_io_sqe *sqes,
                        uint32_t count)
{
    bool store = false;
    bool clients = false;

    for (uint32_t i = 0; i < count; ++i) {
        uint8_t kind = slot_kind(sqes[i].user_data);

        if (VSR_IO_OWNER(sqes[i].user_data) != OWNER) {
            continue;
        }
        if (kind == VSR_IO_SLOT_CLIENTS) {
            clients = true;
        } else if (kind >= VSR_IO_SLOT_WRITE && kind <= VSR_IO_SLOT_FILE) {
            CHECK(!clients);
            store = true;
        }
    }
    w->joined += store && clients ? 1 : 0;
}

/* Counts what an open does to its files. */
static void count_files(struct wrap *w, const struct vsr_io_sqe *sqes,
                        uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        switch (sqes[i].opcode) {
        case VSR_IO_SQE_OPENAT:
            w->clients_opens +=
                strstr(sqes[i].addr, "/clients-") != NULL ? 1u : 0u;
            break;
        case VSR_IO_SQE_WRITE:
        case VSR_IO_SQE_FSYNC:
        case VSR_IO_SQE_FALLOCATE:
        case VSR_IO_SQE_RENAMEAT:
        case VSR_IO_SQE_UNLINKAT:
            w->changes++;
            break;
        default:
            break;
        }
    }
}

static int wrap_submit(void *ctx, const struct vsr_io_sqe *sqes, uint32_t count,
                       uint32_t *taken, uint32_t want, uint64_t min_wait_ns,
                       uint64_t deadline_ns)
{
    struct wrap *w = ctx;

    w->submits++;
    count_files(w, sqes, count);
    if (w->ordered) {
        check_order(w, sqes, count);
    }
    if (w->fail_calls > 0 && count > 0) {
        struct vsr_io_sqe part[BATCH];
        uint32_t take = w->fail_take < count ? w->fail_take : count;
        uint32_t n;

        CHECK(count <= BATCH);
        while (take > 0 && take < count &&
               (sqes[take - 1].flags & VSR_IO_SQE_LINK) != 0) {
            take++;
        }
        memcpy(part, sqes, (size_t)take * sizeof(*sqes));
        n = take;
        for (uint32_t i = take; take > 0 && i < count; ++i) {
            if (sqes[i].opcode == VSR_IO_SQE_PROVIDE) {
                part[n++] = sqes[i];
            }
        }
        if (n > 0) {
            CHECK(w->inner.ops->submit_and_wait(w->inner.ctx, part, n, NULL, 0,
                                                0, 0) == 0);
        }
        if (taken != NULL) {
            *taken = take;
        }
        if (--w->fail_calls == 0) {
            w->fail_take = 0;
        }
        return w->fail_submit;
    }
    return w->inner.ops->submit_and_wait(w->inner.ctx, sqes, count, taken, want,
                                         min_wait_ns, deadline_ns);
}

/* Refuses the next `calls` calls with records with `rc`, each taking `take`
 * records first, and traces vsr_io_run's calls from now on. */
static void wrap_fail(struct wrap *w, int rc, uint32_t calls, uint32_t take)
{
    w->fail_submit = rc;
    w->fail_calls = calls;
    w->fail_take = take;
    w->calls_count = 0;
    w->refused_count = 0;
    w->offered_count = 0;
    w->offering = false;
    w->tracing = true;
}

static uint32_t wrap_reap(void *ctx, struct vsr_io_cqe *cqes, uint32_t capacity)
{
    struct wrap *w = ctx;
    uint32_t n = w->inner.ops->reap(w->inner.ctx, cqes, capacity);

    if (w->logging) {
        for (uint32_t i = 0; i < n && w->log_count < LOG_CQES; ++i) {
            w->log[w->log_count++] = cqes[i];
        }
    }
    return n;
}

static int wrap_register_files(void *ctx, uint32_t slots)
{
    struct wrap *w = ctx;

    return w->inner.ops->register_files(w->inner.ctx, slots);
}

static int wrap_update_file(void *ctx, uint32_t slot, int fd)
{
    struct wrap *w = ctx;

    return w->inner.ops->update_file(w->inner.ctx, slot, fd);
}

static int wrap_register_buffers(void *ctx, uint32_t regions)
{
    struct wrap *w = ctx;

    return w->inner.ops->register_buffers(w->inner.ctx, regions);
}

static int wrap_update_buffer(void *ctx, uint32_t index,
                              const struct vsr_io_region *region)
{
    struct wrap *w = ctx;

    w->buffer_updates++;
    if (w->fail_update_buffer != 0 && region != NULL) {
        int rc = w->fail_update_buffer;

        w->fail_update_buffer = 0;
        return rc;
    }
    return w->inner.ops->update_buffer(w->inner.ctx, index, region);
}

static int wrap_buffer_ring(void *ctx, uint16_t group, uint32_t entries,
                            uint32_t flags, const struct vsr_io_region *memory)
{
    struct wrap *w = ctx;

    return w->inner.ops->buffer_ring(w->inner.ctx, group, entries, flags,
                                     memory);
}

static int wrap_provide(void *ctx, uint16_t group,
                        const struct vsr_io_buffer *buffers, uint32_t count)
{
    struct wrap *w = ctx;

    w->provides++;
    w->provided += count;
    return w->inner.ops->provide(w->inner.ctx, group, buffers, count);
}

static void wrap_wake(void *ctx)
{
    struct wrap *w = ctx;

    w->inner.ops->wake(w->inner.ctx);
}

static const struct vsr_io_executor_ops wrap_ops = {wrap_now,
                                                    wrap_random,
                                                    wrap_submit,
                                                    wrap_reap,
                                                    wrap_register_files,
                                                    wrap_update_file,
                                                    wrap_register_buffers,
                                                    wrap_update_buffer,
                                                    wrap_buffer_ring,
                                                    wrap_provide,
                                                    wrap_wake};

/* -------------------------------------------------------------------------
 * The world
 * ---------------------------------------------------------------------- */

static void trace_event(void *ctx, const struct vsr_sim_trace_event *event)
{
    (void)ctx;
    fprintf(stderr,
            "trace t=%" PRIu64 " kind %u node %u peer %u op %u ud %" PRIx64
            " result %" PRId64 " bytes %" PRIu64 "\n",
            event->now_ns, event->kind, event->node, event->peer, event->opcode,
            event->user_data, event->result, event->bytes);
}

static void world_open(uint32_t nodes, uint64_t seed)
{
    struct vsr_sim_options options;

    CHECK(nodes <= NODES);
    memset(&world, 0, sizeof(world));
    world.durability = VSR_DURABLE;
    memset(&options, 0, sizeof(options));
    options.seed = seed;
    options.nodes = nodes;
    options.block_bytes = BLOCK;
    options.file_slots = FILE_SLOT_BASE + FILE_SLOTS + 8;
    options.buffer_regions = REGION_BASE + BUFFER_REGIONS;
    options.faults.disk.latency_min_ns = 1000;
    options.faults.disk.latency_max_ns = 20000;
    options.faults.disk.fsync_min_ns = 1000;
    options.faults.disk.fsync_max_ns = 50000;
    options.faults.disk.unsynced_keep_ppm = 1000000;
    options.faults.network.delay_min_ns = 1000;
    options.faults.network.delay_max_ns = 50000;
    options.faults.network.stall_reset_ns = 100 * MS;
    options.faults.network.connect_timeout_ns = 100 * MS;
    CHECK(vsr_sim_create(&options, &world.sim) == 0);
    if (getenv("VSR_ENGINE_TRACE") != NULL) {
        static const struct vsr_sim_trace trace = {NULL, trace_event};

        vsr_sim_set_trace(world.sim, &trace);
    }
    world.nodes = nodes;
    world.incarnation = 1;
    for (uint32_t i = 0; i < nodes; ++i) {
        world.node[i].index = i;
    }
}

static void world_close(void)
{
    vsr_sim_destroy(world.sim);
    memset(&world, 0, sizeof(world));
}

static struct vsr_io_address node_address(uint32_t index)
{
    return vsr_sim_address(world.sim, index, (uint16_t)PORT);
}

static struct vsr_io_options engine_options(struct node *n)
{
    struct vsr_io_options options;
    struct vsr_io_limits *l = &options.limits;
    static struct vsr_io_address listen[NODES];

    memset(&options, 0, sizeof(options));
    listen[n->index] = node_address(n->index);
    options.executor = n->ex;
    options.node = n->index + 1;
    options.listen = &listen[n->index];
    options.listen_count = 1;
    options.handshake = VSR_IO_HANDSHAKE_TRUSTED;
    l->replicas = REPLICAS;
    l->nodes = 4;
    l->authorizations = 8;
    l->links = LINKS;
    l->link_queue = 8;
    l->streams = STREAMS;
    l->stream_window = WINDOW;
    l->events = EVENTS;
    l->ops = OPS;
    l->batch = BATCH;
    l->slabs = SLABS;
    l->slab_bytes = SLAB_BYTES;
    l->caller_slabs = 2;
    l->file_slots = FILE_SLOTS;
    l->buffer_regions = BUFFER_REGIONS;
    options.file_slot_base = FILE_SLOT_BASE;
    options.buffer_region_base = REGION_BASE;
    options.buffer_group = GROUP;
    options.owner = OWNER;
    options.nodelay = 1;
    options.connect_backoff_ns = MS;
    options.handshake_timeout_ns = 200 * MS;
    options.idle_timeout_ns = 0;
    options.send_coalesce_bytes = 65536;
    options.zero_copy_bytes = 4096;
    options.stream_chunk_bytes = 1024;
    return options;
}

/* The executor of a node, registered as a process would before init. */
static void node_executor(struct node *n)
{
    memset(&n->wrap, 0, sizeof(n->wrap));
    n->wrap.inner = vsr_sim_executor(world.sim, n->index);
    CHECK(n->wrap.inner.ops != NULL);
    n->ex.ops = &wrap_ops;
    n->ex.ctx = &n->wrap;
    /* The engine's executor: the purity guard over the wrapper, armed
     * around every primitive call (decisions/pure-engine-primitives). */
    n->ex = pure_executor_init(&n->pure, n->ex, true);
    if (!n->registered) {
        /* The tables are executor-wide, registered once per executor. */
        CHECK(n->ex.ops->register_files(n->ex.ctx,
                                        FILE_SLOT_BASE + FILE_SLOTS + 8) == 0);
        CHECK(n->ex.ops->register_buffers(n->ex.ctx,
                                          REGION_BASE + BUFFER_REGIONS) == 0);
        n->registered = true;
    }
}

static struct node *node_open_with(uint32_t index,
                                   const struct vsr_io_options *custom)
{
    struct node *n = &world.node[index];
    struct vsr_io_options options;
    struct vsr_io_layout layout;
    struct vsr_io_region metadata;
    struct vsr_io_region payload;

    memset(n->apps, 0, sizeof(n->apps));
    n->pending_count = 0;
    n->seen_count = 0;
    n->hold_ops = 0;
    n->stream_ends = n->stream_serves = n->stream_data = 0;
    n->stream_data_bytes = n->stream_written = 0;
    n->served_handle = 0;
    n->external_peer = 0;
    n->handshakes = 0;
    n->links_wanted = 0;
    n->hold_serve = false;
    n->hold_data = false;
    n->held_data_count = 0;
    node_executor(n);
    options = custom != NULL ? *custom : engine_options(n);
    options.executor = n->ex;
    CHECK(vsr_io_layout(&options, &layout) == VSR_OK);
    CHECK(layout.metadata.size <= ENGINE_BYTES);
    CHECK(layout.payload.size <= sizeof(payload_memory[index]));
    metadata.base = engine_memory[index];
    metadata.size = layout.metadata.size;
    payload.base = payload_memory[index];
    payload.size = layout.payload.size;
    CHECK(vsr_io_init(&options, &metadata, &payload, &n->io) == VSR_OK);
    n->open = true;
    for (uint32_t r = 0; r < REPLICAS; ++r) {
        n->apps[r].node = n;
        n->apps[r].index = r;
        n->apps[r].next_route = 1;
    }
    return n;
}

static struct node *node_open(uint32_t index)
{
    return node_open_with(index, NULL);
}

/* -------------------------------------------------------------------------
 * The caller's leases and events
 * ---------------------------------------------------------------------- */

static uint64_t lease_counter = 1;

static struct lease_slot *lease_take(struct app *app)
{
    for (uint32_t i = 0; i < LEASES; ++i) {
        struct lease_slot *slot = &app->leases[i];

        if (slot->id == 0) {
            memset(slot, 0, sizeof(*slot));
            slot->id = lease_counter++;
            return slot;
        }
    }
    CHECK(false);
    return NULL;
}

static uint32_t leases_out(const struct app *app)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < LEASES; ++i) {
        count += app->leases[i].id != 0 ? 1u : 0u;
    }
    return count;
}

static void lease_release(struct app *app, uint64_t id)
{
    for (uint32_t i = 0; i < LEASES; ++i) {
        if (app->leases[i].id == id) {
            app->leases[i].id = 0;
            app->releases++;
            return;
        }
    }
    fprintf(stderr,
            "RELEASE of a lease the caller does not hold: %" PRIu64 "\n", id);
    CHECK(false);
}

/* Events for the next submit; the loop is woken as an application queue
 * would wake it from outside. */
static void queue_event(struct node *n, const struct vsr_io_event *event)
{
    CHECK(n->pending_count < PENDING);
    n->pending[n->pending_count++] = *event;
    vsr_io_wake(n->io);
}

static void core_event(struct app *app, uint32_t type, int32_t status,
                       uint64_t id, const void *data, uint64_t lease)
{
    struct vsr_io_event event;

    memset(&event, 0, sizeof(event));
    event.replica = app->replica;
    event.kind = VSR_IO_EVENT_CORE;
    event.event.type = type;
    event.event.status = status;
    event.event.id = id;
    event.event.data = data;
    event.event.lease = lease;
    queue_event(app->node, &event);
}

static void complete_op(struct app *app, uint64_t id, int32_t status)
{
    core_event(app, VSR_EVENT_COMPLETE, status, id, NULL, 0);
}

static struct vsr_id client_id(uint64_t n)
{
    struct vsr_id id = {0xC11E47u, n};

    return id;
}

/* A COMMAND of client n, number `number`, under a fresh lease; the REPLY
 * comes back with the returned route. */
static uint64_t make_request(struct app *app, uint64_t client, uint64_t number,
                             struct vsr_io_event *out)
{
    struct lease_slot *slot = lease_take(app);
    uint64_t route = app->next_route++;

    slot->bytes[0] = (unsigned char)number;
    slot->span.data = slot->bytes;
    slot->span.size = 8;
    slot->blob.spans = &slot->span;
    slot->blob.size = 8;
    slot->blob.count = 1;
    slot->request.id.client = client_id(client);
    slot->request.id.number = number;
    slot->request.epoch = 0;
    slot->request.type = VSR_REQUEST_COMMAND;
    slot->request.body = &slot->blob;
    memset(out, 0, sizeof(*out));
    out->replica = app->replica;
    out->kind = VSR_IO_EVENT_CORE;
    out->event.type = VSR_EVENT_REQUEST;
    out->event.id = route;
    out->event.data = &slot->request;
    out->event.lease = slot->id;
    return route;
}

static uint64_t submit_request(struct app *app, uint64_t client,
                               uint64_t number)
{
    struct vsr_io_event event;
    uint64_t route = make_request(app, client, number, &event);

    queue_event(app->node, &event);
    return route;
}

/* -------------------------------------------------------------------------
 * The application: forwarded ops to events
 * ---------------------------------------------------------------------- */

static struct app *app_of(struct node *n, const struct vsr_io_replica *replica)
{
    for (uint32_t r = 0; r < REPLICAS; ++r) {
        if (n->apps[r].attached && n->apps[r].replica == replica) {
            return &n->apps[r];
        }
    }
    return NULL;
}

static void complete_apply(struct app *app, uint64_t id,
                           const struct vsr_apply *apply)
{
    struct lease_slot *slot = lease_take(app);

    CHECK(apply->batch.count <= 8);
    for (uint32_t i = 0; i < apply->batch.count; ++i) {
        memset(&slot->values[i], 0, sizeof(slot->values[i]));
    }
    slot->applied.results = apply->batch.count > 0 ? slot->values : NULL;
    slot->applied.count = apply->batch.count;
    app->applies++;
    app->applied_entries += apply->batch.count;
    core_event(app, VSR_EVENT_COMPLETE, VSR_IO_OK, id, &slot->applied,
               slot->id);
}

static void app_core_op(struct app *app, const struct vsr_op *op)
{
    const struct vsr_snapshot_task *task;
    const struct vsr_reply *reply;
    struct lease_slot *slot;

    if (app->installs > 0 && app->after_install == 0) {
        app->after_install = op->type + 1;
    }
    switch (op->type) {
    case VSR_OP_APPLY:
        if (app->hold_apply) {
            CHECK(app->held_apply == 0);
            app->held_apply = op->id;
            app->held_data = op->data;
            return;
        }
        complete_apply(app, op->id, op->data);
        return;
    case VSR_OP_READ_READY:
        app->read_ready++;
        complete_op(app, op->id, VSR_IO_OK);
        return;
    case VSR_OP_REPLY:
        reply = op->data;
        app->replies++;
        app->last_reply_status = reply->status;
        if (reply->status == VSR_REPLY_OK) {
            app->replies_ok++;
        }
        if ((reply->flags & VSR_REPLY_EXECUTED) != 0) {
            app->replies_executed++;
        }
        complete_op(app, op->id, VSR_IO_OK);
        return;
    case VSR_OP_SNAPSHOT_CAPTURE:
        task = op->data;
        CHECK(task != NULL && task->checkpoint != NULL);
        CHECK(task->checkpoint->id.hi != 0 || task->checkpoint->id.lo != 0);
        slot = lease_take(app);
        slot->checkpoint = *task->checkpoint;
        app->captures++;
        core_event(app, VSR_EVENT_COMPLETE, VSR_IO_OK, op->id,
                   &slot->checkpoint, slot->id);
        return;
    case VSR_OP_SNAPSHOT_INSTALL:
        app->installs++;
        app->installed = *op;
        app->task = *(const struct vsr_snapshot_task *)op->data;
        memset(&app->task_id, 0, sizeof(app->task_id));
        if (app->task.checkpoint != NULL) {
            app->task_id = app->task.checkpoint->id;
        }
        if (app->hold_install) {
            CHECK(app->held_install == 0);
            app->held_install = op->id;
            return;
        }
        complete_op(app, op->id, VSR_IO_OK);
        return;
    case VSR_OP_SNAPSHOT_FETCH:
    case VSR_OP_SNAPSHOT_SYNC:
    case VSR_OP_SNAPSHOT_DROP:
        app->snapshot_ops++;
        complete_op(app, op->id, VSR_IO_OK);
        return;
    case VSR_OP_RELEASE:
        lease_release(app, op->arg);
        return;
    default:
        fprintf(stderr, "unexpected forwarded op type %u\n", op->type);
        CHECK(false);
    }
}

static void app_op(struct node *n, const struct vsr_io_op *op)
{
    struct app *app;
    struct vsr_io_event event;

    if (n->seen_count < PENDING) {
        n->seen[n->seen_count++] = *op;
    }
    switch (op->kind) {
    case VSR_IO_OP_CORE:
        app = app_of(n, op->replica);
        CHECK(app != NULL);
        app_core_op(app, &op->op);
        return;
    case VSR_IO_OP_STATUS:
        app = app_of(n, op->replica);
        CHECK(app != NULL);
        CHECK(op->op.data != NULL);
        app->status = *(const struct vsr_status *)op->op.data;
        app->statuses++;
        return;
    case VSR_IO_OP_STREAM_END: {
        const struct vsr_io_stream_end *end = op->op.data;

        n->stream_ends++;
        n->stream_end_status = end->status;
        n->stream_end_bytes = end->bytes;
        return;
    }
    case VSR_IO_OP_STREAM_SERVE: {
        const struct vsr_io_stream_serve *serve = op->op.data;

        n->stream_serves++;
        n->served_handle = serve->stream;
        if (n->hold_serve) {
            n->held_serve = op->op.id; /* The stream times out first. */
            return;
        }
        memset(&event, 0, sizeof(event));
        event.kind = VSR_IO_EVENT_COMPLETE;
        event.event.type = VSR_EVENT_COMPLETE;
        event.event.id = op->op.id;
        event.event.status = VSR_IO_OK;
        queue_event(n, &event);
        return;
    }
    case VSR_IO_OP_STREAM_DATA: {
        const struct vsr_io_stream_data *data = op->op.data;

        n->stream_data++;
        n->stream_data_bytes += data->bytes.size;
        if (n->hold_data) {
            CHECK(n->held_data_count < PENDING);
            n->held_data[n->held_data_count++] = op->op.id;
            return;
        }
        memset(&event, 0, sizeof(event));
        event.kind = VSR_IO_EVENT_COMPLETE;
        event.event.type = VSR_EVENT_COMPLETE;
        event.event.id = op->op.id;
        event.event.status = VSR_IO_OK;
        queue_event(n, &event);
        return;
    }
    case VSR_IO_OP_STREAM_WRITTEN:
        n->stream_written++;
        return;
    case VSR_IO_OP_HANDSHAKE: {
        const struct vsr_io_handshake *handshake = op->op.data;

        /* EXTERNAL: the caller authenticates; here it trusts the expected
         * node, or the node the test says dials in. */
        CHECK(n->external_peer != 0);
        n->handshakes++;
        n->handshake_done.node = handshake->direction == VSR_IO_OUTBOUND
                                     ? handshake->node
                                     : n->external_peer;
        memset(&event, 0, sizeof(event));
        event.kind = VSR_IO_EVENT_COMPLETE;
        event.event.type = VSR_EVENT_COMPLETE;
        event.event.id = op->op.id;
        event.event.status = VSR_IO_OK;
        event.event.data = &n->handshake_done;
        queue_event(n, &event);
        return;
    }
    case VSR_IO_OP_LINK_WANTED:
        n->links_wanted++; /* The test dials nothing itself. */
        return;
    default:
        fprintf(stderr, "unexpected rail op kind %u\n", op->kind);
        CHECK(false);
    }
}

/* Submits the pending events; what the engine refuses with AGAIN waits
 * for the next poll, anything else is a test failure unless expected. */
static void submit_pending(struct node *n)
{
    uint32_t consumed = 0;
    int rc;

    if (n->pending_count == 0) {
        return;
    }
    rc = PURE(n, vsr_io_submit(n->io, n->pending, n->pending_count, &consumed));
    if (rc != VSR_OK && rc != VSR_AGAIN) {
        fprintf(stderr, "submit refused event %u: %d\n", consumed, rc);
        CHECK(false);
    }
    memmove(n->pending, n->pending + consumed,
            (size_t)(n->pending_count - consumed) * sizeof(n->pending[0]));
    n->pending_count -= consumed;
}

/* -------------------------------------------------------------------------
 * The loop
 * ---------------------------------------------------------------------- */

static struct vsr_io_cqe foreign[CQES];
static uint32_t foreign_count;

/* One iteration of vsr-io.h's loop: reap, run until quiescent, prepare,
 * block (the simulation records the wait). */
static void iterate(struct node *n)
{
    struct vsr_io_cqe cqes[CQES];
    struct vsr_io_sqe sqes[BATCH];
    struct vsr_io_op ops[OPS];
    uint64_t now = n->ex.ops->now(n->ex.ctx);
    uint32_t reaped = n->ex.ops->reap(n->ex.ctx, cqes, CQES);
    uint32_t count = 0;
    uint64_t deadline = 0;
    uint32_t rounds = 0;

    if (getenv("VSR_ENGINE_TRACE") != NULL) {
        fprintf(stderr, "iterate node %u at %" PRIu64 " reaped %u\n", n->index,
                now, reaped);
    }
    for (uint32_t i = 0; i < reaped; ++i) {
        if (VSR_IO_OWNER(cqes[i].user_data) == OWNER) {
            CHECK(PURE(n, vsr_io_complete(n->io, &cqes[i], 1)) == VSR_OK);
        } else if (foreign_count < CQES) {
            foreign[foreign_count++] = cqes[i];
        }
    }
    n->seen_count = 0;
    for (;;) {
        uint32_t k = 0;
        uint32_t flags = 0;
        uint32_t before;

        CHECK(PURE(n, vsr_io_poll(n->io, now, ops, n->hold_ops != 0 ? 0 : OPS,
                                  &k, &flags)) == VSR_OK);
        for (uint32_t i = 0; i < k; ++i) {
            app_op(n, &ops[i]);
        }
        before = n->pending_count;
        submit_pending(n);
        /* Again while ops came, events went in, or the engine has more. */
        if (k == 0 && n->pending_count == before &&
            ((flags & VSR_IO_POLL_MORE) == 0 || n->hold_ops != 0)) {
            break;
        }
        /* The engine must not stay runnable forever within one iteration
         * (a hot loop between the core and an at-once completion). */
        CHECK(++rounds < 10000);
    }
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    if (n->pending_count > 0) {
        deadline = now;
    }
    if (getenv("VSR_ENGINE_TRACE") != NULL) {
        fprintf(stderr, "  node %u prepared %u deadline %" PRIu64 " fwd %u\n",
                n->index, count, deadline, n->io->forwarded_count);
    }
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 1, 0,
                                     deadline) == 0);
}

typedef bool (*predicate)(void *ctx);

/* Runs every ready node, then advances the clock; true once `until` holds,
 * false after `rounds` or when nothing can happen any more. */
static bool run_nodes(void);

/* The predicate is checked after the nodes ran and before the clock
 * moves, so a test acts at the time the condition arose. */
static bool run_until(predicate until, void *ctx, uint32_t rounds)
{
    for (uint32_t round = 0; round < rounds; ++round) {
        bool ran;

        if (until(ctx)) {
            return true;
        }
        ran = run_nodes();
        if (until(ctx)) {
            return true;
        }
        if (vsr_sim_advance(world.sim) < 0 && !ran) {
            break;
        }
    }
    return until(ctx);
}

/* One round: every ready node iterates, then the clock advances; false
 * when nothing can happen any more. */
static bool run_nodes(void)
{
    bool ran = false;

    for (uint32_t i = 0; i < world.nodes; ++i) {
        struct node *n = &world.node[i];

        if (n->open && vsr_sim_ready(world.sim, i)) {
            iterate(n);
            ran = true;
        }
    }
    return ran;
}

static bool run_round(void)
{
    bool ran = run_nodes();

    return vsr_sim_advance(world.sim) >= 0 || ran;
}

static void run_for(uint64_t ns)
{
    uint64_t end = vsr_sim_now(world.sim) + ns;

    for (uint32_t round = 0; round < 1000000; ++round) {
        if (vsr_sim_now(world.sim) >= end || !run_round()) {
            return;
        }
    }
    CHECK(false);
}

/* -------------------------------------------------------------------------
 * Replicas
 * ---------------------------------------------------------------------- */

static uint64_t round_up(uint64_t value, uint64_t multiple)
{
    return (value + multiple - 1) / multiple * multiple;
}

static struct vsr_io_store_options store_options(void)
{
    struct vsr_io_store_options o;
    uint64_t max_record = 0;
    size_t segment_limit = 0;
    uint64_t header_bytes;

    CHECK(vsr_io_codec_record_limit(&core_limits, &max_record) == VSR_OK);
    CHECK(vsr_io_codec_segment_limit(&core_limits, &segment_limit) == VSR_OK);
    header_bytes = round_up(segment_limit, BLOCK);
    memset(&o, 0, sizeof(o));
    o.block_bytes = BLOCK;
    o.segments = 2;
    o.max_segments = 8;
    o.max_entries = 256;
    o.max_clients = 4;
    o.inflight_writes = 2;
    o.segment_bytes = round_up(header_bytes + 8 * max_record, BLOCK);
    o.write_behind_bytes = (uint64_t)8 * BLOCK;
    o.cache_bytes = round_up(o.write_behind_bytes + 2 * max_record +
                                 2 * header_bytes + BLOCK,
                             BLOCK);
    o.direct_io = 1;
    o.sync_mode = VSR_IO_SYNC_FDATASYNC;
    return o;
}

static struct vsr_id cluster_of(uint64_t n)
{
    struct vsr_id id = {0xC1u, n};

    return id;
}

/* Replica options of `replica_id` in a group of `members` (ids 1..members,
 * all FULL, f = (members - 1) / 2), the store in directory `path`. */
static void app_options(struct app *app, struct vsr_id cluster,
                        uint64_t replica_id, uint32_t members, uint32_t mode)
{
    struct vsr_options *core = &app->options.core;

    memset(&app->options, 0, sizeof(app->options));
    for (uint32_t i = 0; i < members; ++i) {
        app->members[i].id = i + 1;
        app->members[i].role = VSR_MEMBER_FULL;
        app->members[i].reserved = 0;
    }
    app->seed.epoch = 0;
    app->seed.members = app->members;
    app->seed.count = members;
    app->seed.faults = (members - 1) / 2;
    core->cluster = cluster;
    core->incarnation.hi = 0x1Cu;
    core->incarnation.lo = world.incarnation++;
    core->replica = replica_id;
    core->seed = &app->seed;
    core->limits = core_limits;
    core->heartbeat_ns = 10 * MS;
    core->view_timeout_ns = 50 * MS;
    core->retry_ns = 5 * MS;
    core->transfer_timeout_ns = 100 * MS;
    core->start_mode = mode;
    core->join_role = mode == VSR_START_JOIN ? VSR_MEMBER_FULL : 0;
    core->durability = world.durability;
    core->batch_delay_ns = world.batch_delay_ns;
    app->options.store = store_options();
    if (world.max_clients != 0) {
        app->options.store.max_clients = world.max_clients;
    }
    snprintf(app->path, sizeof(app->path), "c%" PRIu64 "-r%" PRIu64, cluster.lo,
             replica_id);
    app->options.path = app->path;
}

/* A directory in the node's root, made through its executor with the
 * caller's owner tag. */
static void make_directory(struct node *n, const char *path)
{
    struct vsr_io_sqe sqe;
    uint64_t user_data = VSR_IO_USER_DATA(APP_OWNER, 0xD1);

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_MKDIRAT;
    sqe.fd = VSR_SIM_ROOT;
    sqe.addr = path;
    sqe.length = 0755;
    sqe.user_data = user_data;
    foreign_count = 0;
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, &sqe, 1, NULL, 0, 0, 0) == 0);
    for (uint32_t i = 0; i < 1000; ++i) {
        struct vsr_io_cqe cqe;

        if (n->ex.ops->reap(n->ex.ctx, &cqe, 1) == 1) {
            if (VSR_IO_OWNER(cqe.user_data) == OWNER) {
                /* Another replica's record, in flight since before. */
                CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
                continue;
            }
            CHECK(cqe.user_data == user_data);
            CHECK(cqe.result == 0 || cqe.result == -EEXIST);
            return;
        }
        (void)vsr_sim_advance(world.sim);
    }
    CHECK(false);
}

/* The replica's attach with its status; NULL, the app left unattached, when
 * the engine refuses. */
static struct app *app_try_attach(struct node *n, uint32_t r,
                                  struct vsr_id cluster, uint64_t replica_id,
                                  uint32_t members, uint32_t mode, int *status)
{
    struct app *app = &n->apps[r];
    struct vsr_io_replica_layout layout;
    struct vsr_io_region metadata;
    struct vsr_io_region tail;

    memset(app->leases, 0, sizeof(app->leases));
    app->statuses = 0;
    app->replies = app->replies_ok = app->replies_executed = 0;
    app->applies = app->applied_entries = app->releases = 0;
    app->captures = app->snapshot_ops = app->read_ready = 0;
    app->hold_apply = false;
    app->held_apply = 0;
    app->installs = 0;
    app->after_install = 0;
    app->hold_install = false;
    app->held_install = 0;
    app_options(app, cluster, replica_id, members, mode);
    if (mode != VSR_START_RECOVER) {
        make_directory(n, app->path);
    }
    CHECK(vsr_io_replica_layout(n->io, &app->options, &layout) == VSR_OK);
    CHECK(layout.metadata.size <= REPLICA_BYTES);
    CHECK(layout.metadata.alignment <= 4096);
    CHECK(layout.tail.size <= TAIL_BYTES && layout.tail.alignment <= 4096);
    metadata.base = replica_memory[n->index][r];
    metadata.size = REPLICA_BYTES;
    tail.base = tail_memory[n->index][r];
    tail.size = TAIL_BYTES;
    *status =
        vsr_io_attach(n->io, &app->options, &metadata, &tail, &app->replica);
    app->attached = *status == VSR_OK;
    return app->attached ? app : NULL;
}

static struct app *app_attach(struct node *n, uint32_t r, struct vsr_id cluster,
                              uint64_t replica_id, uint32_t members,
                              uint32_t mode)
{
    int status;
    struct app *app =
        app_try_attach(n, r, cluster, replica_id, members, mode, &status);

    CHECK(status == VSR_OK);
    CHECK(app != NULL && app->replica != NULL);
    return app;
}

static bool app_normal(void *ctx)
{
    const struct app *app = ctx;

    return app->statuses > 0 && app->status.state == VSR_STATE_NORMAL;
}

static bool app_stopped(void *ctx)
{
    const struct app *app = ctx;

    return app->replica->state == VSR_IO_REPLICA_STOPPED;
}

struct replies_at_least {
    const struct app *app;
    uint64_t replies;
};

static bool replies_reached(void *ctx)
{
    const struct replies_at_least *want = ctx;

    return want->app->replies >= want->replies;
}

/* Everything the store packed has been written (not necessarily
 * flushed). */
static bool store_written(void *ctx)
{
    const struct app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store.written >= store.readable && store.unwritten_bytes == 0;
}

static void stop_app(struct app *app)
{
    core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
    CHECK(run_until(app_stopped, app, 20000));
}

static bool detached(void *ctx)
{
    struct app *app = ctx;
    const struct vsr_io_store *store = &app->replica->store;
    uint32_t log_slot = store->file_slot;
    uint32_t dir_slot = store->dir_slot;

    if (vsr_io_detach(app->replica) != VSR_OK) {
        return false;
    }
    /* The log's file and the directory's stay open until now. */
    CHECK(log_slot != VSR_IO_INDEX_NONE && dir_slot != VSR_IO_INDEX_NONE);
    CHECK(vsr_io_engine_slot_clearing(app->node->io, log_slot));
    CHECK(vsr_io_engine_slot_clearing(app->node->io, dir_slot));
    CHECK(store->dir_slot == VSR_IO_INDEX_NONE);
    return true;
}

static void detach_app(struct app *app)
{
    CHECK(run_until(detached, app, 20000));
    app->attached = false;
    CHECK(leases_out(app) == 0);
    CHECK(vsr_deinit(vsr_io_replica_core(app->replica)) == VSR_OK);
}

static bool node_closed(void *ctx)
{
    const struct node *n = ctx;
    struct vsr_io_stats stats;

    vsr_io_get_stats(n->io, &stats);
    return stats.closed != 0;
}

/* vsr_io_close from outside the loop: woken so its prepare issues the
 * teardown. */
static void close_io(struct node *n)
{
    CHECK(PURE(n, vsr_io_close(n->io)) == VSR_OK);
    vsr_io_wake(n->io);
}

static void close_node(struct node *n)
{
    close_io(n);
    CHECK(run_until(node_closed, n, 20000));
    CHECK(vsr_io_deinit(n->io) == VSR_OK);
    n->open = false;
}

/* A peer listener can still own a socket (or a just-accepted descriptor) with
 * no slot currently live. A caller relying on stats.closed must get a chance
 * to prepare and reap the CLOSE. Drive the listener records by hand to put
 * the ACCEPT on either side of the engine close without a timing race. */
static void test_close_listener(void)
{
    for (unsigned race = 0; race < 2; ++race) {
        struct vsr_io_sqe sqes[BATCH];
        uint64_t deadline;
        uint32_t count;
        uint64_t setup = 0;
        const int peer_fd = 91;

        world_open(1, 21);
        struct node *n = node_open(0);
        uint32_t links = n->io->links.links_count;

        if (!race) {
            /* No link room at prepare: the chain ends at LISTEN. */
            n->io->links.links_count = 0;
        }
        CHECK(PURE(n, vsr_io_prepare(n->io, 1, sqes, BATCH, &count,
                                     &deadline)) == VSR_OK);
        n->io->links.links_count = links;
        for (uint32_t i = 0; i < count; ++i) {
            if (sqes[i].opcode ==
                (race ? VSR_IO_SQE_ACCEPT : VSR_IO_SQE_LISTEN)) {
                CHECK((sqes[i].flags & VSR_IO_SQE_LINK) == 0);
                setup = sqes[i].user_data;
            }
        }
        CHECK(setup != 0);
        struct vsr_io_cqe cqe = {.user_data = setup};
        if (!race) {
            CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
        }
        CHECK(PURE(n, vsr_io_close(n->io)) == VSR_OK);
        CHECK(!node_closed(n));
        CHECK(PURE(n, vsr_io_prepare(n->io, 1, sqes, BATCH, &count,
                                     &deadline)) == VSR_OK);
        CHECK(count == (race ? 2u : 1u));
        CHECK(sqes[count - 1].opcode == VSR_IO_SQE_CLOSE);
        CHECK((sqes[count - 1].flags & VSR_IO_SQE_FIXED_FILE) != 0);
        for (uint32_t i = 0; i < count; ++i) {
            const struct vsr_io_cqe done = {.user_data = sqes[i].user_data};

            CHECK(PURE(n, vsr_io_complete(n->io, &done, 1)) == VSR_OK);
        }
        if (race) {
            cqe.result = peer_fd;
            CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
            CHECK(!node_closed(n));
            CHECK(PURE(n, vsr_io_prepare(n->io, 1, sqes, BATCH, &count,
                                         &deadline)) == VSR_OK);
            CHECK(count == 1 && sqes[0].opcode == VSR_IO_SQE_CLOSE);
            CHECK(sqes[0].flags == 0 && sqes[0].fd == peer_fd);
            cqe = (struct vsr_io_cqe){.user_data = sqes[0].user_data};
            CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
        }
        CHECK(node_closed(n));
        CHECK(vsr_io_deinit(n->io) == VSR_OK);
        n->open = false;
        world_close();
    }
}

/* The engine's leases and slabs are all back once nothing is outstanding. */
static void check_idle_replica(const struct app *app)
{
    const struct vsr_io_replica *rep = app->replica;

    CHECK(rep->completions_count == 0);
    CHECK(rep->priority_count == 0);
    CHECK(rep->events_count == 0);
    CHECK(rep->messages_count == 0);
    CHECK(rep->leases_free == rep->regions_count);
}

/* -------------------------------------------------------------------------
 * Tests: one replica through the loop
 * ---------------------------------------------------------------------- */

/* NEW over an empty directory: the first poll steps the core with TIME
 * alone, its RECOVERY LOAD opens the store (NOT_FOUND, then the log is
 * created), the core boots to NORMAL and the first STATUS makes the
 * replica RUNNING; requests commit, apply and reply; STOP, detach, close
 * and deinit end it with every lease and slab back. */
static void test_single_replica(void)
{
    struct node *n;
    struct app *app;
    struct replies_at_least want;
    struct vsr_io_stats stats;
    struct vsr_status core;
    struct vsr_io_store_status store;

    world_open(1, 1);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(app->replica->state == VSR_IO_REPLICA_OPENING);
    CHECK(vsr_io_replica_find(n->io, cluster_of(1), 1) == app->replica);
    CHECK(vsr_io_replica_find(n->io, cluster_of(1), 2) == NULL);
    CHECK(vsr_io_replica_find(n->io, cluster_of(2), 1) == NULL);
    CHECK(vsr_io_replica_core(app->replica) != NULL);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(app->replica->state == VSR_IO_REPLICA_RUNNING);
    CHECK(app->replica->store.state == VSR_IO_STORE_READY);
    CHECK(app->status.primary == 1);
    for (uint64_t i = 1; i <= 5; ++i) {
        submit_request(app, 1, i);
        want.app = app;
        want.replies = i;
        CHECK(run_until(replies_reached, &want, 20000));
    }
    CHECK(app->replies_ok == 5 && app->replies_executed == 5);
    CHECK(app->applied_entries >= 5);
    vsr_io_replica_status(app->replica, &core, &store);
    CHECK(core.state == VSR_STATE_NORMAL && core.committed >= 5);
    CHECK(store.readable >= 5 && store.durable >= 1);
    vsr_io_get_stats(n->io, &stats);
    CHECK(stats.replicas == 1 && stats.writes > 0 && stats.flushes > 0);
    run_for(20 * MS);
    stop_app(app);
    CHECK(app->status.state == VSR_STATE_STOPPED);
    check_idle_replica(app);
    detach_app(app);
    vsr_io_get_stats(n->io, &stats);
    CHECK(stats.replicas == 0);
    close_node(n);
    world_close();
}

/* -------------------------------------------------------------------------
 * Tests: the routing of one update (docs/design/io/engine.md, "Op routing"),
 * through the seam
 * ---------------------------------------------------------------------- */

/* One loop iteration without core steps: the store and snapshot polls,
 * prepare, submission, the simulated clock, completions. The routing
 * tests drive the modules this way and read the completions themselves. */
static void pump(struct node *n)
{
    struct vsr_io_cqe cqes[CQES];
    struct vsr_io_sqe sqes[BATCH];
    uint64_t now = n->ex.ops->now(n->ex.ctx);
    uint64_t deadline = 0;
    uint32_t count = 0;
    uint32_t reaped;

    for (uint32_t r = 0; r < REPLICAS; ++r) {
        if (n->apps[r].attached) {
            PURE_VOID(n,
                      vsr_io_store_poll(n->io, n->apps[r].replica->index, now));
            PURE_VOID(n, vsr_io_snapshots_poll(n->io, n->apps[r].replica->index,
                                               now));
        }
    }
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0, 0) ==
          0);
    (void)vsr_sim_advance(world.sim);
    reaped = n->ex.ops->reap(n->ex.ctx, cqes, CQES);
    if (getenv("VSR_ENGINE_TRACE") != NULL) {
        fprintf(stderr, "iterate node %u at %" PRIu64 " reaped %u\n", n->index,
                now, reaped);
    }
    for (uint32_t i = 0; i < reaped; ++i) {
        if (VSR_IO_OWNER(cqes[i].user_data) == OWNER) {
            CHECK(PURE(n, vsr_io_complete(n->io, &cqes[i], 1)) == VSR_OK);
        }
    }
}

/* The store's queued completions join the replica's ring, as the poll
 * does. */
static void drain_store(struct vsr_io_replica *rep)
{
    struct vsr_io_completion completion;

    while (vsr_io_store_next_completion(&rep->store, &completion)) {
        vsr_io_engine_complete_core(rep, &completion);
    }
}

/* Takes op's completion off the replica's internal ring (pumping the node
 * until it is there); returns its engine lease index, NONE without. */
/* A completion the routing decided at once waits in the deferred ring
 * for the replica's retry_ns (decisions/step-loop); true when op's is there,
 * then taken off it. */
static bool take_deferred(struct vsr_io_replica *rep, uint64_t op,
                          int32_t status)
{
    uint32_t capacity = rep->options.limits.operations;

    for (uint32_t i = 0; i < rep->deferred_count; ++i) {
        uint32_t at = (rep->deferred_head + i) % capacity;

        if (rep->deferred[at].op != op) {
            continue;
        }
        CHECK(rep->deferred[at].status == status);
        CHECK(rep->deferred[at].due == rep->io->now + rep->options.retry_ns);
        for (uint32_t j = i; j > 0; --j) {
            rep->deferred[(rep->deferred_head + j) % capacity] =
                rep->deferred[(rep->deferred_head + j - 1) % capacity];
        }
        rep->deferred_head = (rep->deferred_head + 1) % capacity;
        rep->deferred_count--;
        return true;
    }
    return false;
}

static uint32_t take_completion(struct node *n, struct vsr_io_replica *rep,
                                uint64_t op, int32_t status)
{
    for (uint32_t round = 0; round < 2000; ++round) {
        uint32_t capacity = rep->options.limits.operations;

        if (take_deferred(rep, op, status)) {
            return VSR_IO_INDEX_NONE;
        }
        drain_store(rep);
        for (uint32_t i = 0; i < rep->completions_count; ++i) {
            uint32_t at = (rep->completions_head + i) % capacity;
            struct vsr_io_queued_event found = rep->completions[at];

            if (found.event.id != op) {
                continue;
            }
            if (found.event.status != status) {
                fprintf(stderr, "op %" PRIu64 " completed %d, not %d\n", op,
                        found.event.status, status);
                CHECK(false);
            }
            for (uint32_t j = i; j > 0; --j) {
                rep->completions[(rep->completions_head + j) % capacity] =
                    rep->completions[(rep->completions_head + j - 1) %
                                     capacity];
            }
            rep->completions_head = (rep->completions_head + 1) % capacity;
            rep->completions_count--;
            if (found.lease != VSR_IO_INDEX_NONE) {
                /* The core would have accepted the event. */
                rep->leases[found.lease].state = VSR_IO_LEASE_STATE_LEASED;
            }
            return found.lease;
        }
        pump(n);
    }
    fprintf(stderr, "op %" PRIu64 " never completed\n", op);
    CHECK(false);
    return VSR_IO_INDEX_NONE;
}

static bool completion_queued(struct vsr_io_replica *rep, uint64_t op)
{
    uint32_t capacity = rep->options.limits.operations;

    for (uint32_t i = 0; i < rep->deferred_count; ++i) {
        if (rep->deferred[(rep->deferred_head + i) % capacity].op == op) {
            return true;
        }
    }
    drain_store(rep);
    for (uint32_t i = 0; i < rep->completions_count; ++i) {
        if (rep->completions[(rep->completions_head + i) % capacity].event.id ==
            op) {
            return true;
        }
    }
    return false;
}

/* Crafted store transactions: the identity and hard state at 1, then
 * CLIENTS records. */
struct txn {
    struct vsr_store store;
    struct vsr_change changes[2];
    struct vsr_store_identity identity;
    struct vsr_hard_state hard;
    struct vsr_epoch epoch;
    struct vsr_client_record records[2];
};

static struct txn txns[16];

static const struct vsr_store *txn_identity(const struct app *app)
{
    struct txn *t = &txns[1];

    memset(t, 0, sizeof(*t));
    t->identity.cluster = app->options.core.cluster;
    t->identity.replica = app->options.core.replica;
    t->identity.durability = VSR_DURABLE;
    t->epoch.current = &app->seed;
    t->epoch.phase = VSR_EPOCH_STEADY;
    t->hard.epoch = &t->epoch;
    t->hard.state = VSR_HARD_NORMAL;
    t->hard.role = VSR_MEMBER_FULL;
    t->changes[0].type = VSR_STORE_IDENTITY;
    t->changes[0].count = 1;
    t->changes[0].data = &t->identity;
    t->changes[1].type = VSR_STORE_HARD_STATE;
    t->changes[1].count = 1;
    t->changes[1].data = &t->hard;
    t->store.sequence = 1;
    t->store.changes = t->changes;
    t->store.count = 2;
    return &t->store;
}

static const struct vsr_store *txn_clients(uint64_t sequence, uint64_t client,
                                           uint64_t number, uint64_t op)
{
    struct txn *t = &txns[sequence];

    CHECK(sequence < 16);
    memset(t, 0, sizeof(*t));
    t->records[0].request.client = client_id(client);
    t->records[0].request.number = number;
    t->records[0].op = op;
    t->changes[0].type = VSR_STORE_CLIENTS;
    t->changes[0].count = 1;
    t->changes[0].data = t->records;
    t->store.sequence = sequence;
    t->store.changes = t->changes;
    t->store.count = 1;
    return &t->store;
}

static struct vsr_op make_op(uint32_t type, uint64_t id, const void *data,
                             uint64_t arg)
{
    struct vsr_op op;

    memset(&op, 0, sizeof(op));
    op.type = type;
    op.id = id;
    op.data = data;
    op.arg = arg;
    return op;
}

static void route(struct app *app, const struct vsr_op *ops, uint32_t count)
{
    PURE_VOID(app->node, vsr_io_engine_route(app->replica, ops, count));
}

static struct vsr_store_read client_read(uint64_t sequence, uint64_t client)
{
    struct vsr_store_read read;

    memset(&read, 0, sizeof(read));
    read.sequence = sequence;
    read.client = client_id(client);
    read.max_bytes = core_limits.result_bytes;
    read.type = VSR_LOAD_CLIENT;
    read.max_count = 1;
    return read;
}

/* A replica whose core never steps, its store opened by a crafted
 * RECOVERY LOAD (NEW: NOT_FOUND, the log created) and given the identity
 * and a client record of client 1 at sequence 2. */
static struct app *seam_replica(struct node *n, uint32_t members)
{
    static struct vsr_store_read recovery;
    struct app *app =
        app_attach(n, 0, cluster_of(9), 1, members, VSR_START_NEW);
    struct vsr_op ops[2];

    memset(&recovery, 0, sizeof(recovery));
    recovery.type = VSR_LOAD_RECOVERY;
    recovery.max_count = 1;
    ops[0] = make_op(VSR_OP_LOAD, 1, &recovery, 0);
    route(app, ops, 1);
    CHECK(app->replica->store.state == VSR_IO_STORE_OPENING);
    CHECK(take_completion(n, app->replica, 1, VSR_IO_NOT_FOUND) ==
          VSR_IO_INDEX_NONE);
    ops[0] = make_op(VSR_OP_STORE, 2, txn_identity(app), 0);
    ops[1] = make_op(VSR_OP_STORE, 3, txn_clients(2, 1, 1, 1), 0);
    route(app, ops, 2);
    CHECK(take_completion(n, app->replica, 2, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    CHECK(take_completion(n, app->replica, 3, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    CHECK(app->replica->store.readable == 2);
    CHECK(app->replica->store.state == VSR_IO_STORE_READY);
    return app;
}

static const struct vsr_io_forwarded *forwarded_at(const struct vsr_io *io,
                                                   uint32_t i)
{
    return &io->forwarded[(io->forwarded_head + i) % io->options.limits.ops];
}

/* decisions/one-client-record-version: within one update every LOAD is routed
 * before any STORE, so a CLIENT load naming the stored sequence is answered
 * from it, not RETRY behind the STORE the same update carries; SYNC and RECLAIM
 * after them; the rest in emission order. */
static void test_route_order(void)
{
    struct node *n;
    struct app *app;
    struct vsr_io_replica *rep;
    struct vsr_store_read read;
    struct vsr_op ops[6];
    struct vsr_read_fence fence;
    struct vsr_apply apply;
    uint32_t lease;
    uint32_t slab;

    world_open(1, 2);
    n = node_open(0);
    app = seam_replica(n, 1);
    rep = app->replica;
    /* STORE of client 1's next record, then a LOAD at sequence 2. */
    read = client_read(2, 1);
    ops[0] = make_op(VSR_OP_STORE, 10, txn_clients(3, 1, 2, 2), 0);
    ops[1] = make_op(VSR_OP_LOAD, 11, &read, 0);
    route(app, ops, 2);
    lease = take_completion(n, rep, 11, VSR_IO_OK);
    CHECK(lease != VSR_IO_INDEX_NONE);
    CHECK(take_completion(n, rep, 10, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    CHECK(rep->store.readable == 3);
    /* The same shape one sequence later, in emission order, would answer
     * RETRY: the LOAD names sequence 3 while client 1's record moved. */
    read = client_read(3, 1);
    ops[0] = make_op(VSR_OP_STORE, 12, txn_clients(4, 1, 3, 3), 0);
    ops[1] = make_op(VSR_OP_LOAD, 13, &read, 0);
    route(app, ops, 1);
    route(app, ops + 1, 1);
    CHECK(take_completion(n, rep, 13, VSR_IO_RETRY) == VSR_IO_INDEX_NONE);
    CHECK(take_completion(n, rep, 12, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    /* RELEASE of the LOAD's engine lease: region and slab back; a
     * repeated or stale id is counted and ignored. */
    CHECK(rep->leases[lease].state == VSR_IO_LEASE_STATE_LEASED);
    CHECK(rep->leases_free == rep->regions_count - 1);
    /* The record was hot: the result is a copy in a slab the lease holds
     * (decisions/hot-load-copies), and the RELEASE alone frees it. */
    slab = rep->leases[lease].slab;
    CHECK(slab != VSR_IO_INDEX_NONE &&
          n->io->pool.entries[slab].state != VSR_IO_SLAB_FREE);
    ops[0] = make_op(VSR_OP_RELEASE, 0, NULL, vsr_io_lease_id(rep, lease));
    route(app, ops, 1);
    CHECK(rep->leases[lease].state == VSR_IO_LEASE_STATE_FREE);
    CHECK(rep->leases_free == rep->regions_count);
    CHECK(n->io->pool.entries[slab].state == VSR_IO_SLAB_FREE);
    CHECK(n->io->releases_rejected == 0);
    route(app, ops, 1);
    CHECK(n->io->releases_rejected == 1);
    CHECK(n->io->forwarded_count == 0);
    /* The forwarded kinds keep their order around the store's ops. */
    memset(&fence, 0, sizeof(fence));
    memset(&apply, 0, sizeof(apply));
    read = client_read(4, 1);
    ops[0] = make_op(VSR_OP_READ_READY, 20, &fence, 0);
    ops[1] = make_op(VSR_OP_SYNC, 21, NULL, 4);
    ops[2] = make_op(VSR_OP_APPLY, 22, &apply, 0);
    ops[3] = make_op(VSR_OP_LOAD, 23, &read, 0);
    ops[4] = make_op(VSR_OP_RELEASE, 0, NULL, 77);
    ops[5] = make_op(VSR_OP_RECLAIM, 24, NULL, 1);
    route(app, ops, 6);
    CHECK(n->io->forwarded_count == 3);
    CHECK(forwarded_at(n->io, 0)->op.kind == VSR_IO_OP_CORE);
    CHECK(forwarded_at(n->io, 0)->op.replica == rep);
    CHECK(forwarded_at(n->io, 0)->op.op.id == 20);
    CHECK(forwarded_at(n->io, 0)->op.op.data == &fence);
    CHECK(forwarded_at(n->io, 1)->op.op.id == 22);
    CHECK(forwarded_at(n->io, 1)->op.op.type == VSR_OP_APPLY);
    CHECK(forwarded_at(n->io, 2)->op.op.type == VSR_OP_RELEASE);
    CHECK(forwarded_at(n->io, 2)->op.op.arg == 77);
    lease = take_completion(n, rep, 23, VSR_IO_OK);
    CHECK(take_completion(n, rep, 21, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    CHECK(take_completion(n, rep, 24, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    ops[0] = make_op(VSR_OP_RELEASE, 0, NULL, vsr_io_lease_id(rep, lease));
    route(app, ops, 1);
    CHECK(rep->leases_free == rep->regions_count);
    world_close();
}

/* SEND, REPLY, RECOVERY, malformed ops and the snapshot ops. */
static void test_route_kinds(void)
{
    static struct vsr_message message;
    static struct vsr_reply reply;
    static struct vsr_store_read recovery;
    static struct vsr_snapshot_task task;
    static struct vsr_checkpoint template;
    static struct vsr_epoch epoch;
    struct node *n;
    struct app *app;
    struct vsr_io_replica *rep;
    struct vsr_io_address address;
    struct vsr_op ops[4];
    uint32_t node2;
    struct vsr_snapshot_task sync_task;

    world_open(2, 3);
    n = node_open(0);
    app = seam_replica(n, 3);
    rep = app->replica;
    /* SEND: to an authorized member it waits in its node's queue (the
     * link completes it); to an unknown member RETRY at once. */
    address = node_address(1);
    CHECK(PURE(n, vsr_io_node_set(n->io, 2, &address)) == VSR_OK);
    CHECK(PURE(n, vsr_io_authorize(n->io, app->options.core.cluster, 2, 2)) ==
          VSR_OK);
    node2 = vsr_io_links_node_index(&n->io->links, 2);
    CHECK(node2 != VSR_IO_INDEX_NONE);
    memset(&message, 0, sizeof(message));
    message.cluster = app->options.core.cluster;
    message.from = 1;
    message.type = VSR_MSG_PREPARE_OK;
    message.number = 1;
    ops[0] = make_op(VSR_OP_SEND, 30, &message, 2);
    ops[1] = make_op(VSR_OP_SEND, 31, &message, 3);
    route(app, ops, 2);
    CHECK(n->io->links.nodes[node2].queue_count == 1);
    CHECK(!completion_queued(rep, 30));
    /* The refused SEND's RETRY waits retry_ns (decisions/step-loop), and
     * prepare wakes the loop for it. */
    CHECK(rep->deferred_count == 1);
    {
        struct vsr_io_sqe sqes[BATCH];
        uint64_t now = n->ex.ops->now(n->ex.ctx);
        uint64_t deadline = 0;
        uint32_t count = 0;

        CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count,
                                     &deadline)) == VSR_OK);
        CHECK(deadline <= rep->deferred[rep->deferred_head].due);
        CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0,
                                         0) == 0);
    }
    CHECK(take_completion(n, rep, 31, VSR_IO_RETRY) == VSR_IO_INDEX_NONE);
    /* REPLY: forwarded, whatever its status. */
    memset(&reply, 0, sizeof(reply));
    reply.request.client = client_id(7);
    reply.status = VSR_REPLY_NOT_PRIMARY;
    ops[0] = make_op(VSR_OP_REPLY, 32, &reply, 5);
    route(app, ops, 1);
    CHECK(n->io->forwarded_count == 1);
    CHECK(forwarded_at(n->io, 0)->op.op.id == 32);
    CHECK(forwarded_at(n->io, 0)->op.op.arg == 5);
    /* A second RECOVERY LOAD finds the store open: FAILED, not lost. */
    memset(&recovery, 0, sizeof(recovery));
    recovery.type = VSR_LOAD_RECOVERY;
    ops[0] = make_op(VSR_OP_LOAD, 34, &recovery, 0);
    /* Malformed ops complete FAILED rather than hang the core. */
    ops[1] = make_op(VSR_OP_LOAD, 35, NULL, 0);
    ops[2] = make_op(VSR_OP_STORE, 36, NULL, 0);
    route(app, ops, 3);
    CHECK(take_completion(n, rep, 34, VSR_IO_FAILED) == VSR_IO_INDEX_NONE);
    CHECK(take_completion(n, rep, 35, VSR_IO_FAILED) == VSR_IO_INDEX_NONE);
    CHECK(take_completion(n, rep, 36, VSR_IO_FAILED) == VSR_IO_INDEX_NONE);
    /* FETCH from a member no node is authorized for: RETRY at once. */
    memset(&epoch, 0, sizeof(epoch));
    epoch.current = &app->seed;
    memset(&template, 0, sizeof(template));
    template.id.hi = 0xF;
    template.id.lo = 0xE;
    template.op = 1;
    template.epoch = &epoch;
    memset(&task, 0, sizeof(task));
    task.op = 1;
    task.peer = 3;
    task.checkpoint = &template;
    ops[0] = make_op(VSR_OP_SNAPSHOT_FETCH, 37, &task, 0);
    /* INSTALL is forwarded verbatim. */
    ops[1] = make_op(VSR_OP_SNAPSHOT_INSTALL, 38, &task, 0);
    /* A SYNC of an id the registry lacks is taken: forwarded by the
     * module's poll with the core's id. */
    memset(&sync_task, 0, sizeof(sync_task));
    sync_task.checkpoint = &template;
    ops[2] = make_op(VSR_OP_SNAPSHOT_SYNC, 39, &sync_task, 0);
    route(app, ops, 3);
    CHECK(take_completion(n, rep, 37, VSR_IO_RETRY) == VSR_IO_INDEX_NONE);
    CHECK(n->io->forwarded_count == 2);
    CHECK(forwarded_at(n->io, 1)->op.op.id == 38);
    CHECK(forwarded_at(n->io, 1)->op.op.type == VSR_OP_SNAPSHOT_INSTALL);
    world_close();
}

/* A CAPTURE routed with the STOREs of its update snapshots the client
 * table after them (STOREs first, decisions/one-client-record-version): the
 * core's capture fence keeps later CLIENTS changes out, and the module
 * snapshots what the task's sequence covers. */
static void test_route_capture(void)
{
    static struct vsr_snapshot_task task;
    static struct vsr_checkpoint template;
    static struct vsr_epoch epoch;
    struct node *n;
    struct app *app;
    struct vsr_io_replica *rep;
    struct vsr_op ops[2];

    world_open(1, 4);
    n = node_open(0);
    app = seam_replica(n, 1);
    rep = app->replica;
    memset(&epoch, 0, sizeof(epoch));
    epoch.current = &app->seed;
    memset(&template, 0, sizeof(template));
    template.op = 1;
    template.epoch = &epoch;
    memset(&task, 0, sizeof(task));
    task.op = 1;
    task.sequence = 3;
    task.checkpoint = &template;
    ops[0] = make_op(VSR_OP_SNAPSHOT_CAPTURE, 40, &task, 0);
    ops[1] = make_op(VSR_OP_STORE, 41, txn_clients(3, 2, 1, 2), 0);
    route(app, ops, 2);
    CHECK(rep->store.clients_sequence == 3);
    CHECK(rep->snapshots.capture != VSR_IO_INDEX_NONE);
    /* Both clients are in the captured table: 1 (sequence 2) and 2. */
    CHECK(rep->snapshots.writer.count == 2);
    CHECK(take_completion(n, rep, 41, VSR_IO_OK) == VSR_IO_INDEX_NONE);
    world_close();
}

/* -------------------------------------------------------------------------
 * Tests: the public functions' documented statuses
 * ---------------------------------------------------------------------- */

static struct vsr_io_region region_of(void *base, size_t size)
{
    struct vsr_io_region region;

    region.base = base;
    region.size = size;
    return region;
}

static int layout_status(struct node *n,
                         const struct vsr_io_replica_options *options)
{
    struct vsr_io_replica_layout layout;
    int rc = vsr_io_replica_layout(n->io, options, &layout);

    if (rc != VSR_OK) {
        CHECK(layout.metadata.size == 0 && layout.tail.size == 0);
    }
    return rc;
}

static void test_attach_errors(void)
{
    static char long_path[VSR_IO_ENGINE_PATH_BYTES + 1];
    struct node *n;
    struct app *app;
    struct app *other;
    struct vsr_io_replica_options o;
    struct vsr_io_replica_layout layout;
    struct vsr_io_region metadata;
    struct vsr_io_region tail;
    struct vsr_io_replica *out;
    struct vsr_io_replica fake;
    struct vsr_status core;
    struct vsr_io_store_status store;
    struct vsr_io_stats stats;
    size_t bytes = 0;
    size_t alignment = 0;
    size_t tail_bytes = 0;
    size_t tail_alignment = 0;

    world_open(1, 5);
    n = node_open(0);
    app = &n->apps[0];
    app_options(app, cluster_of(1), 1, 1, VSR_START_NEW);
    make_directory(n, app->path);
    /* Layout. */
    CHECK(vsr_io_replica_layout(n->io, &app->options, NULL) == VSR_EINVAL);
    memset(&layout, 0xEE, sizeof(layout));
    CHECK(vsr_io_replica_layout(NULL, &app->options, &layout) == VSR_EINVAL);
    CHECK(layout.metadata.size == 0 && layout.tail.size == 0);
    CHECK(vsr_io_replica_layout(n->io, NULL, &layout) == VSR_EINVAL);
    CHECK(vsr_io_replica_layout(n->io, &app->options, &layout) == VSR_OK);
    CHECK(layout.metadata.size > 0 && layout.tail.size > 0);
    CHECK(vsr_io_replica_size(n->io, &app->options, &bytes, &alignment,
                              &tail_bytes, &tail_alignment) == VSR_OK);
    CHECK(bytes == layout.metadata.size &&
          alignment == layout.metadata.alignment);
    CHECK(tail_bytes == layout.tail.size &&
          tail_alignment == layout.tail.alignment);
    CHECK(vsr_io_replica_size(n->io, &app->options, NULL, &alignment,
                              &tail_bytes, &tail_alignment) == VSR_EINVAL);
    o = app->options;
    o.reserved = 1;
    CHECK(layout_status(n, &o) == VSR_EINVAL);
    o = app->options;
    o.path = NULL;
    CHECK(layout_status(n, &o) == VSR_EINVAL);
    o.path = "";
    CHECK(layout_status(n, &o) == VSR_EINVAL);
    memset(long_path, 'p', VSR_IO_ENGINE_PATH_BYTES);
    long_path[VSR_IO_ENGINE_PATH_BYTES] = 0;
    o.path = long_path;
    CHECK(layout_status(n, &o) == VSR_EINVAL);
    long_path[VSR_IO_ENGINE_PATH_BYTES - 1] = 0;
    CHECK(layout_status(n, &o) == VSR_OK);
    o = app->options;
    o.core.heartbeat_ns = 0; /* The core's verdict. */
    CHECK(layout_status(n, &o) == VSR_EINVAL);
    o = app->options;
    o.core.limits.input_leases = 1; /* Below transfers + 8. */
    CHECK(layout_status(n, &o) == VSR_ELIMIT);
    o = app->options;
    o.store.block_bytes = 500; /* The store's verdict. */
    CHECK(layout_status(n, &o) == VSR_EINVAL);
    o = app->options;
    o.store.inflight_writes = VSR_IO_ENGINE_INFLIGHT_WRITES_MAX + 1;
    CHECK(layout_status(n, &o) == VSR_ELIMIT);
    o.store.inflight_writes = VSR_IO_ENGINE_INFLIGHT_WRITES_MAX;
    CHECK(layout_status(n, &o) == VSR_OK);
    o = app->options;
    o.core.limits.message_bytes =
        (uint64_t)(4u * SLAB_BYTES); /* Beyond a slab. */
    CHECK(layout_status(n, &o) == VSR_ELIMIT);
    /* Attach. */
    metadata = region_of(replica_memory[0][0], REPLICA_BYTES);
    tail = region_of(tail_memory[0][0], TAIL_BYTES);
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, NULL) ==
          VSR_EINVAL);
    out = &fake;
    CHECK(vsr_io_attach(NULL, &app->options, &metadata, &tail, &out) ==
          VSR_EINVAL);
    CHECK(out == NULL);
    CHECK(vsr_io_attach(n->io, NULL, &metadata, &tail, &out) == VSR_EINVAL);
    CHECK(vsr_io_attach(n->io, &app->options, NULL, &tail, &out) == VSR_EINVAL);
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, NULL, &out) ==
          VSR_EINVAL);
    o = app->options;
    o.store.max_clients = 0;
    CHECK(vsr_io_attach(n->io, &o, &metadata, &tail, &out) == VSR_EINVAL);
    /* A log too small for an entry beside a checkpoint (decisions/log-room),
     * whatever it may grow to, is refused before its directory is opened: the
     * attach itself calls no executor, and leaves nothing to run. */
    o = app->options;
    o.store.segment_bytes = 56832;
    CHECK(o.store.segments == 2 && o.store.max_segments == 8);
    CHECK(layout_status(n, &o) == VSR_ELIMIT);
    {
        char path[64];
        uint64_t size = 0;

        CHECK(PURE(n, vsr_io_attach(n->io, &o, &metadata, &tail, &out)) ==
              VSR_ELIMIT);
        CHECK(out == NULL && n->io->replicas_count == 0);
        CHECK(n->io->replicas[0].state == VSR_IO_REPLICA_FREE);
        run_for(5 * MS);
        CHECK(snprintf(path, sizeof(path), "%s/log", app->path) > 0);
        CHECK(vsr_sim_file_size(world.sim, n->index, path, &size) != 0);
    }
    metadata.base = replica_memory[0][0] + 8;
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, &out) ==
          VSR_EINVAL);
    metadata = region_of(replica_memory[0][0], layout.metadata.size - 1);
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, &out) ==
          VSR_ELIMIT);
    metadata = region_of(replica_memory[0][0], REPLICA_BYTES);
    tail.base = tail_memory[0][0] + 8;
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, &out) ==
          VSR_EINVAL);
    tail = region_of(tail_memory[0][0], layout.tail.size - 1);
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, &out) ==
          VSR_ELIMIT);
    tail = region_of(tail_memory[0][0], TAIL_BYTES);
    /* The executor refuses the tail registration: its errno, nothing
     * attached. */
    n->wrap.fail_update_buffer = -EBUSY;
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, &out) ==
          -EBUSY);
    CHECK(out == NULL && n->io->replicas_count == 0);
    CHECK(n->io->replicas[0].state == VSR_IO_REPLICA_FREE);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    /* One replica per cluster; limits.replicas of them. */
    other = &n->apps[1];
    app_options(other, cluster_of(1), 2, 1, VSR_START_JOIN);
    metadata = region_of(replica_memory[0][1], REPLICA_BYTES);
    tail = region_of(tail_memory[0][1], TAIL_BYTES);
    CHECK(vsr_io_attach(n->io, &other->options, &metadata, &tail, &out) ==
          VSR_EINVAL);
    other = app_attach(n, 1, cluster_of(2), 1, 1, VSR_START_NEW);
    app_options(&n->apps[1], cluster_of(3), 1, 1, VSR_START_NEW);
    CHECK(vsr_io_attach(n->io, &n->apps[1].options, &metadata, &tail, &out) ==
          VSR_EBUSY);
    app_options(&n->apps[1], cluster_of(2), 1, 1, VSR_START_NEW);
    /* Detach: EINVAL for what is no attached replica, EBUSY until the
     * STATUS reporting STOPPED. */
    CHECK(vsr_io_detach(NULL) == VSR_EINVAL);
    memset(&fake, 0, sizeof(fake));
    fake.io = n->io;
    CHECK(vsr_io_detach(&fake) == VSR_EINVAL);
    CHECK(vsr_io_detach(app->replica) == VSR_EBUSY);
    CHECK(PURE(n, vsr_io_close(n->io)) == VSR_EBUSY);
    /* Accessors tolerate NULL. */
    memset(&core, 0xEE, sizeof(core));
    memset(&store, 0xEE, sizeof(store));
    vsr_io_replica_status(NULL, &core, &store);
    CHECK(core.state == 0 && core.committed == 0 && store.readable == 0);
    vsr_io_replica_status(app->replica, NULL, NULL);
    CHECK(vsr_io_replica_core(NULL) == NULL);
    CHECK(vsr_io_replica_find(NULL, cluster_of(1), 1) == NULL);
    CHECK(vsr_io_replica_find(n->io, cluster_of(2), 1) == other->replica);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(run_until(app_normal, other, 20000));
    stop_app(app);
    stop_app(other);
    detach_app(app);
    CHECK(vsr_io_detach(app->replica) == VSR_EINVAL); /* Already FREE. */
    detach_app(other);
    vsr_io_get_stats(n->io, &stats);
    CHECK(stats.replicas == 0);
    close_node(n);
    /* A closing engine attaches nothing. */
    n = node_open(0);
    close_io(n);
    app = &n->apps[0];
    app_options(app, cluster_of(1), 1, 1, VSR_START_RECOVER);
    metadata = region_of(replica_memory[0][0], REPLICA_BYTES);
    tail = region_of(tail_memory[0][0], TAIL_BYTES);
    CHECK(vsr_io_attach(n->io, &app->options, &metadata, &tail, &out) ==
          VSR_EINVAL);
    CHECK(run_until(node_closed, n, 20000));
    CHECK(vsr_io_deinit(n->io) == VSR_OK);
    world_close();
}

/* The other entry points' argument checks and the node calls. */
static void test_entry_errors(void)
{
    struct node *n;
    struct vsr_io_sqe sqes[BATCH];
    struct vsr_io_op ops[4];
    struct vsr_io_cqe cqe;
    struct vsr_io_node_status status;
    struct vsr_io_address address;
    uint32_t count = 7;
    uint32_t flags = 7;
    uint64_t deadline = 0;
    uint64_t rejected;

    world_open(2, 6);
    n = node_open(0);
    /* poll */
    CHECK(vsr_io_poll(NULL, 1, ops, 4, &count, &flags) == VSR_EINVAL);
    CHECK(count == 0 && flags == 0);
    CHECK(PURE(n, vsr_io_poll(n->io, 1, ops, 4, NULL, &flags)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_poll(n->io, 1, ops, 4, &count, NULL)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_poll(n->io, 1, NULL, 4, &count, &flags)) ==
          VSR_EINVAL);
    CHECK(PURE(n, vsr_io_poll(n->io, VSR_NO_DEADLINE, ops, 4, &count,
                              &flags)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_poll(n->io, 1, NULL, 0, &count, &flags)) == VSR_OK);
    /* The clock never goes back for the core. */
    CHECK(PURE(n, vsr_io_poll(n->io, 5000, ops, 4, &count, &flags)) == VSR_OK);
    CHECK(n->io->now == 5000);
    CHECK(PURE(n, vsr_io_poll(n->io, 4000, ops, 4, &count, &flags)) == VSR_OK);
    CHECK(n->io->now == 5000);
    /* prepare */
    CHECK(vsr_io_prepare(NULL, 1, sqes, BATCH, &count, &deadline) ==
          VSR_EINVAL);
    CHECK(PURE(n, vsr_io_prepare(n->io, 1, NULL, BATCH, &count, &deadline)) ==
          VSR_EINVAL);
    CHECK(PURE(n, vsr_io_prepare(n->io, 1, sqes, BATCH, NULL, &deadline)) ==
          VSR_EINVAL);
    CHECK(PURE(n, vsr_io_prepare(n->io, 1, sqes, BATCH, &count, NULL)) ==
          VSR_EINVAL);
    CHECK(PURE(n, vsr_io_prepare(n->io, VSR_NO_DEADLINE, sqes, BATCH, &count,
                                 &deadline)) == VSR_EINVAL);
    /* A LINK chain never spans batches: four records at least. */
    CHECK(PURE(n, vsr_io_prepare(n->io, 1, sqes, VSR_IO_ENGINE_BATCH_MIN - 1,
                                 &count, &deadline)) == VSR_EINVAL);
    CHECK(count == 0 && deadline == VSR_NO_DEADLINE);
    /* complete: a foreign owner, a bad index and a free slot are dropped
     * and counted by the slot table. */
    memset(&cqe, 0, sizeof(cqe));
    CHECK(vsr_io_complete(NULL, &cqe, 1) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_complete(n->io, NULL, 1)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_complete(n->io, NULL, 0)) == VSR_OK);
    rejected = n->io->slots.rejected;
    memset(&cqe, 0, sizeof(cqe));
    cqe.user_data = VSR_IO_USER_DATA(APP_OWNER, 5);
    CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
    cqe.user_data = VSR_IO_USER_DATA(OWNER, UINT64_C(0xFFFFFF) << 24);
    CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
    cqe.user_data = VSR_IO_USER_DATA(OWNER, (uint64_t)VSR_IO_SLOT_WRITE << 48);
    CHECK(PURE(n, vsr_io_complete(n->io, &cqe, 1)) == VSR_OK);
    CHECK(n->io->slots.rejected == rejected + 3);
    /* run */
    CHECK(vsr_io_run(NULL, NULL) == VSR_EINVAL);
    /* Nodes: thin over the link module. */
    address = node_address(1);
    CHECK(vsr_io_node_set(NULL, 2, &address) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_set(n->io, VSR_IO_NO_NODE, &address)) ==
          VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_set(n->io, 2, &address)) == VSR_OK);
    CHECK(PURE(n, vsr_io_node_set(n->io, 3, NULL)) ==
          VSR_OK); /* Caller-dialed. */
    CHECK(PURE(n, vsr_io_node_set(n->io, 4, &address)) == VSR_OK);
    CHECK(PURE(n, vsr_io_node_set(n->io, 5, &address)) == VSR_OK);
    CHECK(PURE(n, vsr_io_node_set(n->io, 6, &address)) ==
          VSR_ELIMIT); /* 4 nodes. */
    CHECK(vsr_io_authorize(NULL, cluster_of(1), 2, 2) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_authorize(n->io, cluster_of(1), 2, 9)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_authorize(n->io, cluster_of(1), 2, 2)) == VSR_OK);
    CHECK(PURE(n, vsr_io_authorize(n->io, cluster_of(1), 2, VSR_IO_NO_NODE)) ==
          VSR_OK);
    CHECK(vsr_io_node_status(NULL, 2, &status) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_status(n->io, 2, NULL)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_status(n->io, 9, &status)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_status(n->io, 2, &status)) == VSR_OK);
    CHECK(status.state == VSR_IO_NODE_UNLINKED && status.links == 0);
    CHECK(vsr_io_node_clear(NULL, 2) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_clear(n->io, 9)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_node_clear(n->io, 5)) == VSR_OK);
    CHECK(PURE(n, vsr_io_node_status(n->io, 5, &status)) == VSR_EINVAL);
    CHECK(vsr_io_adopt(NULL, 3, 2, 0) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_adopt(n->io, -1, 2, 0)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_adopt(n->io, 3, 9, 0)) ==
          VSR_EINVAL); /* Unknown node. */
    CHECK(PURE(n, vsr_io_adopt(n->io, 3, 1, 0)) ==
          VSR_EINVAL); /* The engine. */
    CHECK(PURE(n, vsr_io_adopt(n->io, 3, 2, VSR_IO_ADOPT_OUTBOUND)) ==
          VSR_EINVAL);
    close_node(n);
    world_close();
}

/* vsr_io_submit's statuses: EINVAL for what the engine never queues,
 * AGAIN for a full queue, and the refusals once STOP was submitted. A client
 * beyond max_clients is the core's to answer. */
static void test_submit_errors(void)
{
    struct node *n;
    struct app *app;
    struct vsr_io_event events[EVENTS + 2] = {0};
    struct vsr_io_event event;
    struct vsr_io_stream_open open;
    struct vsr_io_stream_write write;
    struct vsr_io_replica fake;
    struct lease_slot *slot;
    uint32_t consumed = 7;

    world_open(1, 7);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(PURE(n, vsr_io_submit(n->io, events, 1, NULL)) == VSR_EINVAL);
    CHECK(vsr_io_submit(NULL, events, 1, &consumed) == VSR_EINVAL);
    CHECK(consumed == 0);
    CHECK(PURE(n, vsr_io_submit(n->io, NULL, 1, &consumed)) == VSR_EINVAL);
    CHECK(PURE(n, vsr_io_submit(n->io, NULL, 0, &consumed)) == VSR_OK);
    /* The core's own event types, a stranger's replica, malformed leases,
     * an unknown kind: EINVAL at their index. */
    memset(events, 0, sizeof(events));
    for (uint32_t i = 0; i < 2; ++i) {
        events[i].replica = app->replica;
        events[i].kind = VSR_IO_EVENT_CORE;
        events[i].event.type = VSR_EVENT_CHECKPOINT;
    }
    events[1].event.type = VSR_EVENT_TIME;
    CHECK(PURE(n, vsr_io_submit(n->io, events, 2, &consumed)) == VSR_EINVAL);
    CHECK(consumed == 1);
    event = events[0];
    event.event.type = VSR_EVENT_MESSAGE;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event = events[0];
    event.replica = NULL;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    memset(&fake, 0, sizeof(fake));
    fake.io = n->io;
    event.replica = &fake;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.replica = &n->io->replicas[1]; /* FREE. */
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event = events[0];
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = 999;
    event.event.lease = VSR_IO_LEASE_ENGINE | 1;
    event.event.data = &event;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.event.lease = 0; /* Data without a lease. */
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.event.lease = 5; /* A lease without data. */
    event.event.data = NULL;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event = events[0];
    event.kind = 99;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    CHECK(consumed == 0);
    /* A REQUEST without a client, or without its body. */
    make_request(app, 1, 1, &event);
    slot = NULL;
    for (uint32_t i = 0; i < LEASES; ++i) {
        if (app->leases[i].id == event.event.lease) {
            slot = &app->leases[i];
        }
    }
    CHECK(slot != NULL);
    slot->request.id.client.hi = 0;
    slot->request.id.client.lo = 0;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    lease_release(app, slot->id);
    /* A full queue: AGAIN at the first event that does not fit. */
    for (uint32_t i = 0; i < EVENTS + 1; ++i) {
        events[i] = events[0];
    }
    CHECK(app->replica->events_count == 1); /* The CHECKPOINT above. */
    CHECK(PURE(n, vsr_io_submit(n->io, events, EVENTS + 1, &consumed)) ==
          VSR_AGAIN);
    CHECK(consumed == EVENTS - 1);
    CHECK(app->replica->events_count == EVENTS);
    make_request(app, 1, 1, &event);
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_AGAIN);
    CHECK(app->replica->store.clients_count == 0);
    run_for(5 * MS);
    CHECK(app->replica->events_count == 0);
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_OK);
    /* max_clients is 4: the fifth is taken, and answered LIMIT. */
    for (uint64_t c = 2; c <= 5; ++c) {
        make_request(app, c, 1, &event);
        CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_OK);
    }
    {
        struct replies_at_least want = {app, 5};

        CHECK(run_until(replies_reached, &want, 20000));
    }
    CHECK(app->replies == 5 && app->replies_ok == 4);
    CHECK(app->replica->store.clients_count == 4);
    make_request(app, 2, 2, &event);
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_OK);
    /* Rails with ids that are not outstanding. */
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_COMPLETE;
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = 12345; /* A HANDSHAKE id never issued. */
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.event.id = VSR_IO_STREAM_OP_SERVE | 3;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.event.id = VSR_IO_STREAM_OP_DATA | 3;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.id = 1;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    memset(&open, 0, sizeof(open));
    open.node = 9; /* Unknown. */
    event.event.data = &open;
    event.event.lease = 1;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.kind = VSR_IO_EVENT_STREAM_WRITE;
    event.event.data = NULL;
    event.event.lease = 0;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    memset(&write, 0, sizeof(write));
    write.stream = 77;
    write.kind = VSR_IO_WRITE_FILE;
    write.slot = 100;
    write.length = 1;
    event.event.data = &write;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.kind = VSR_IO_EVENT_STREAM_CLOSE;
    event.event.id = 77;
    event.event.data = NULL;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    /* STOP: the caller's other events are refused from then on, a
     * COMPLETE and another STOP are not. */
    memset(&event, 0, sizeof(event));
    event.replica = app->replica;
    event.kind = VSR_IO_EVENT_CORE;
    event.event.type = VSR_EVENT_STOP;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_OK);
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_OK);
    event.event.type = VSR_EVENT_CHECKPOINT;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    make_request(app, 3, 2, &event);
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    lease_release(app, event.event.lease);
    CHECK(run_until(app_stopped, app, 20000));
    /* STOPPED: every core event is refused. */
    memset(&event, 0, sizeof(event));
    event.replica = app->replica;
    event.kind = VSR_IO_EVENT_CORE;
    event.event.type = VSR_EVENT_STOP;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = 1;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_EINVAL);
    detach_app(app);
    close_node(n);
    world_close();
}

/* An event the core refuses is dropped, not retried forever: the caller's
 * lease comes back through a RELEASE op and the drop is counted; a
 * REQUEST queued behind a STOP meets that fate, as the STOP is fed first
 * (7.1's order). */
static void test_refused_events(void)
{
    struct node *n;
    struct app *app;
    struct lease_slot *slot;
    uint64_t replies;

    world_open(1, 8);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(n->io->events_rejected == 0);
    /* A COMPLETE for an op the core never emitted, with data. */
    slot = lease_take(app);
    core_event(app, VSR_EVENT_COMPLETE, VSR_IO_OK, 0xDEAD, &slot->applied,
               slot->id);
    run_for(2 * MS);
    CHECK(slot->id == 0); /* Released. */
    CHECK(n->io->events_rejected == 1 && app->replica->rejected == 1);
    /* Without data: dropped and counted, nothing to release. */
    complete_op(app, 0xBEEF, VSR_IO_OK);
    run_for(2 * MS);
    CHECK(n->io->events_rejected == 2);
    CHECK(leases_out(app) == 0);
    /* A REQUEST submitted before a STOP in the same batch. */
    replies = app->replies;
    (void)submit_request(app, 1, 1);
    core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
    CHECK(run_until(app_stopped, app, 20000));
    CHECK(app->replies == replies);
    CHECK(n->io->events_rejected == 3);
    CHECK(leases_out(app) == 0);
    detach_app(app);
    close_node(n);
    world_close();
}

/* The lease slot of a made event. */
static struct lease_slot *slot_of(struct app *app,
                                  const struct vsr_io_event *event)
{
    for (uint32_t i = 0; i < LEASES; ++i) {
        if (app->leases[i].id == event->event.lease) {
            return &app->leases[i];
        }
    }
    CHECK(false);
    return NULL;
}

/* A REQUEST vsr_io_submit takes and the core refuses: its `reserved` is
 * nonzero. */
static void make_malformed(struct app *app, uint64_t client, uint64_t number,
                           struct vsr_io_event *event)
{
    make_request(app, client, number, event);
    slot_of(app, event)->request.reserved = 1;
}

static int submit_event(struct app *app, const struct vsr_io_event *event)
{
    uint32_t consumed = 0;

    return PURE(app->node, vsr_io_submit(app->node->io, event, 1, &consumed));
}

struct releases_at_least {
    const struct app *app;
    uint64_t releases;
};

static bool releases_reached(void *ctx)
{
    const struct releases_at_least *want = ctx;

    return want->app->releases >= want->releases;
}

/* Submits a malformed REQUEST and runs until its RELEASE op came back. */
static void refuse_request(struct app *app, uint64_t client, uint64_t number)
{
    struct releases_at_least want = {app, app->releases + 1};
    uint64_t rejected = app->replica->rejected;
    uint64_t replies = app->replies;
    struct vsr_io_event event;

    make_malformed(app, client, number, &event);
    CHECK(submit_event(app, &event) == VSR_OK);
    CHECK(run_until(releases_reached, &want, 20000));
    for (uint32_t i = 0; i < LEASES; ++i) {
        CHECK(app->leases[i].id != event.event.lease);
    }
    CHECK(app->replica->rejected == rejected + 1);
    CHECK(app->replies == replies);
}

/* A REQUEST the core refuses at its step takes no place in the client table:
 * with max_clients 1, malformed ones under fresh client ids leave it to the
 * first good one. */
static void test_refused_requests(void)
{
    struct node *n;
    struct app *app;
    struct vsr_io_event event;
    struct replies_at_least want;

    world_open(1, 31);
    world.max_clients = 1;
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    for (uint64_t client = 1; client <= 3; ++client) {
        refuse_request(app, client, 1);
    }
    want.app = app;
    for (uint64_t client = 4; client <= 5; ++client) {
        make_request(app, client, 1, &event);
        CHECK(submit_event(app, &event) == VSR_OK);
        want.replies = client - 3;
        CHECK(run_until(replies_reached, &want, 20000));
        CHECK(app->last_reply_status ==
              (client == 4 ? VSR_REPLY_OK : VSR_REPLY_LIMIT));
    }
    stop_app(app);
    check_idle_replica(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* What the store has room for reaches the core ahead of the step's other
 * events (decisions/host-reports-room): no entry and no number of clients
 * before the store is READY, and a number that fell holds back a REQUEST that
 * was already queued. The status shows the last one given. */
static void test_room_first(void)
{
    struct vsr_io_store_status status;
    struct vsr_io_store *store;
    struct node *n;
    struct app *app;
    struct vsr_io_event event;
    struct replies_at_least want;
    uint64_t end;

    world_open(1, 33);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    store = &app->replica->store;
    iterate(n);
    CHECK(store->state != VSR_IO_STORE_READY);
    CHECK(store->room_given == 1 && store->room == 0);
    CHECK(store->client_room_given == 0);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(store->room >= 1 && store->room == vsr_io_store_entry_room(store));
    CHECK(store->client_room_given == 1 && store->client_room == 4);
    vsr_io_replica_status(app->replica, NULL, &status);
    CHECK(status.room == store->room);

    /* No place for a client: LIMIT, whatever the core knew before. */
    want.app = app;
    want.replies = 1;
    make_request(app, 1, 1, &event);
    CHECK(submit_event(app, &event) == VSR_OK);
    store->options.max_clients = 0;
    iterate(n);
    CHECK(store->client_room == 0);
    CHECK(app->replies == 1 && app->last_reply_status == VSR_REPLY_LIMIT);
    store->options.max_clients = 4;

    /* No room for an entry: the REQUEST waits in the core. */
    iterate(n);
    make_request(app, 2, 1, &event);
    queue_event(n, &event);
    want.replies = 2;
    CHECK(run_until(replies_reached, &want, 20000));
    run_for(5 * MS);
    make_request(app, 2, 2, &event);
    CHECK(submit_event(app, &event) == VSR_OK);
    store->options.max_entries =
        (uint32_t)(store->log_end - store->retained_begin);
    end = store->log_end;
    iterate(n);
    CHECK(app->replica->events_count == 0);
    vsr_io_replica_status(app->replica, NULL, &status);
    CHECK(status.room == 0);
    CHECK(store->log_end == end && store->stores_count == 0);
    CHECK(app->replies == 2);
    store->options.max_entries = store_options().max_entries;
    vsr_io_wake(n->io);
    want.replies = 3;
    CHECK(run_until(replies_reached, &want, 20000));
    CHECK(app->replies_ok == 2 && app->applied_entries == 2);
    vsr_io_replica_status(app->replica, NULL, &status);
    CHECK(status.room == store->room && status.room >= 1);

    /* One entry at most, again after each: the core took every STORE off the
     * number it had, so it is told the same one again. */
    store->options.max_segments = store->slots;
    store->costs.entry *= vsr_io_store_entry_room(store) * 2 / 3;
    vsr_io_wake(n->io);
    run_for(5 * MS);
    CHECK(store->room == 1);
    for (uint64_t number = 3; number <= 5; ++number) {
        make_request(app, 2, number, &event);
        queue_event(n, &event);
        want.replies++;
        CHECK(run_until(replies_reached, &want, 20000));
        CHECK(store->room == 1 && app->last_reply_status == VSR_REPLY_OK);
    }
    stop_app(app);
    check_idle_replica(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* A refused REQUEST whose RELEASE finds no room in the forwarded ring stays
 * queued until there is some. With one place left in the ring, one step takes a
 * READ, whose READ_READY fills it, and refuses the malformed REQUEST behind
 * it. */
static void test_queued_refusal(void)
{
    static const struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE,
                                                    VSR_READ_CAUSAL, 0};
    struct node *n;
    struct app *app;
    struct vsr_io_event event;

    world_open(1, 32);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    n->hold_ops = 1;
    while (n->io->forwarded_count < OPS - 1) {
        make_malformed(app, 1, 1, &event);
        queue_event(n, &event);
        iterate(n);
    }
    CHECK(app->replica->events_count == 0);
    core_event(app, VSR_EVENT_READ, 0, 77, &barrier, lease_take(app)->id);
    make_malformed(app, 2, 1, &event);
    queue_event(n, &event);
    iterate(n);
    CHECK(n->io->forwarded_count == OPS);
    CHECK(app->replica->events_count == 1);
    n->hold_ops = 0;
    vsr_io_wake(n->io);
    run_for(5 * MS);
    CHECK(app->read_ready == 1);
    CHECK(app->replica->events_count == 0);
    CHECK(leases_out(app) == 0);
    stop_app(app);
    check_idle_replica(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* STATUS: one per poll with STATE_CHANGED, copied into its ring entry;
 * the replica is STOPPED once the STATUS reporting it is forwarded, and
 * detach waits until no forwarded op names the replica. The poll's flags
 * say what is left in the ring. */
static void test_status_and_flags(void)
{
    struct node *n;
    struct app *app;
    struct vsr_io_op ops[4];
    const struct vsr_status *status;
    uint32_t count = 0;
    uint32_t flags = 0;
    uint64_t now;
    uint32_t statuses;

    world_open(1, 9);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(app->statuses >= 1);
    statuses = app->statuses;
    run_for(50 * MS);
    CHECK(app->statuses == statuses); /* Nothing changed: no STATUS. */
    /* STOP with the caller's ops held: the STATUS waits in the ring. */
    n->hold_ops = 1;
    core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
    CHECK(run_until(app_stopped, app, 20000));
    CHECK(n->io->forwarded_count >= 1);
    CHECK(vsr_io_detach(app->replica) == VSR_EBUSY);
    now = n->ex.ops->now(n->ex.ctx);
    CHECK(PURE(n, vsr_io_poll(n->io, now, NULL, 0, &count, &flags)) == VSR_OK);
    CHECK(count == 0);
    CHECK(flags == (VSR_IO_POLL_MORE | VSR_IO_POLL_OUTPUT_FULL));
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, 1, &count, &flags)) == VSR_OK);
    CHECK(count == 1);
    if (n->io->forwarded_count > 0) {
        CHECK(flags == (VSR_IO_POLL_MORE | VSR_IO_POLL_OUTPUT_FULL));
    }
    while (ops[0].kind != VSR_IO_OP_STATUS) {
        CHECK(ops[0].kind == VSR_IO_OP_CORE);
        app_op(n, &ops[0]);
        CHECK(PURE(n, vsr_io_poll(n->io, now, ops, 1, &count, &flags)) ==
              VSR_OK);
        CHECK(count == 1);
    }
    CHECK(ops[0].replica == app->replica);
    status = ops[0].op.data;
    CHECK(status->state == VSR_STATE_STOPPED);
    CHECK((const unsigned char *)status >=
              (const unsigned char *)n->io->forwarded &&
          (const unsigned char *)status <
              (const unsigned char *)(n->io->forwarded + OPS));
    CHECK(ops[0].op.id == 0);
    app_op(n, &ops[0]);
    n->hold_ops = 0;
    detach_app(app);
    close_node(n);
    world_close();
}

/* A disk with no room, until it has some. */
static void world_full(bool full)
{
    struct vsr_sim_faults faults;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = 1000;
    faults.disk.latency_max_ns = 20000;
    faults.disk.fsync_min_ns = 1000;
    faults.disk.fsync_max_ns = 50000;
    faults.disk.unsynced_keep_ppm = 1000000;
    faults.disk.enospc_ppm = full ? 1000000 : 0;
    faults.network.delay_min_ns = 1000;
    faults.network.delay_max_ns = 50000;
    faults.network.stall_reset_ns = 100 * MS;
    faults.network.connect_timeout_ns = 100 * MS;
    vsr_sim_set_faults(world.sim, &faults);
}

static bool app_waiting(void *ctx)
{
    const struct app *app = ctx;

    return app->statuses > 0 && app->replica->store.waiting != 0;
}

static bool app_detached(void *ctx)
{
    return vsr_io_detach(((struct app *)ctx)->replica) == VSR_OK;
}

/* The wait of an open reaches the caller: one STATUS op when the store
 * starts waiting for room, none for the tries after it, and one when it goes
 * on. */
static void test_status_waiting(void)
{
    for (uint32_t variant = 0; variant < 2; ++variant) {
        struct node *n;
        struct app *app;
        struct vsr_io_store_status store;
        uint32_t statuses;
        uint32_t mode = variant != 0 ? VSR_START_RECOVER : VSR_START_NEW;

        world_open(1, 31 + variant);
        n = node_open(0);
        make_directory(n, "c1-r1");
        world_full(true);
        app = app_attach(n, 0, cluster_of(1), 1, 1, mode);
        CHECK(run_until(app_waiting, app, 20000));
        vsr_io_replica_status(app->replica, NULL, &store);
        CHECK(store.waiting == ENOSPC && store.error == 0);
        if (mode == VSR_START_NEW) {
            CHECK(app->statuses == 1); /* The core has nothing to say. */
        }
        run_for(100 * MS); /* What the core of a RECOVER says. */
        statuses = app->statuses;
        run_for(10000 * MS); /* Many tries: nothing changed. */
        CHECK(app->statuses == statuses && app_waiting(app));
        world_full(false);
        while (app->replica->store.waiting != 0) {
            CHECK(app->statuses == statuses);
            CHECK(run_round());
        }
        CHECK(app->statuses == statuses + 1);
        vsr_io_replica_status(app->replica, NULL, &store);
        CHECK(store.waiting == 0);
        if (mode == VSR_START_NEW) {
            CHECK(run_until(app_normal, app, 20000));
        }
        stop_app(app);
        detach_app(app);
        close_node(n);
        world_close();
    }
}

/* A STOP ends the wait of an open, under NEW and under RECOVER, whether it
 * comes during the wait or before it, while the log is opened: the replica
 * reaches STOPPED, with no STATUS after that one, and detaches. A RECOVER
 * stopped that early has its core STOPPED before the creation waits. */
static void test_stop_waiting(void)
{
    for (uint32_t variant = 0; variant < 4; ++variant) {
        bool early = variant >> 1 != 0;
        struct node *n;
        struct app *app;
        uint32_t statuses;
        uint32_t mode = (variant & 1) != 0 ? VSR_START_RECOVER : VSR_START_NEW;

        world_open(1, 41 + variant);
        n = node_open(0);
        make_directory(n, "c1-r1");
        world_full(true);
        app = app_attach(n, 0, cluster_of(1), 1, 1, mode);
        while (early && app->replica->store.state != VSR_IO_STORE_OPENING) {
            CHECK(run_round());
        }
        CHECK(early || run_until(app_waiting, app, 20000));
        core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
        vsr_io_wake(n->io);
        CHECK(run_until(app_stopped, app, 20000));
        statuses = app->statuses;
        CHECK((app->replica->store.state == VSR_IO_STORE_CREATING) ==
              (variant == 3));
        run_for(50 * MS);
        CHECK(app->replica->store.state == VSR_IO_STORE_FAILED);
        CHECK(app->replica->store.waiting == 0);
        CHECK(app->statuses == statuses);
        CHECK(app->status.state == VSR_STATE_STOPPED);
        CHECK(run_until(app_detached, app, 20000));
        app->attached = false;
        CHECK(vsr_deinit(vsr_io_replica_core(app->replica)) == VSR_OK);
        close_node(n);
        world_close();
    }
}

/* A running store whose disk is full waits too: one STATUS op when the wait
 * starts, none for the tries after it, and one when it ends. Under VSR_DURABLE
 * the SYNC waits with it, and the core says so (VSR_WAITING_STORE) in one more
 * once its STORE is view_timeout_ns old, and in one when that STORE is safe.
 * The replica stays NORMAL and answers nothing as executed that isn't on media.
 * Under VSR_DURABLE it then waits for its disk and answers the request that
 * waits BUSY (decisions/stuck-disk-stands-aside), and the request asked again
 * is answered once the disk works; under VSR_REPLICATED it was answered. */
static void test_running_store_waits(void)
{
    for (uint32_t variant = 0; variant < 2; ++variant) {
        struct node *n;
        struct app *app;
        struct replies_at_least want;
        struct vsr_io_store_status store;
        uint32_t statuses;
        const uint32_t core = variant == 0 ? 1 : 0;

        world_open(1, 51 + variant);
        world.durability = variant == 0 ? VSR_DURABLE : VSR_REPLICATED;
        n = node_open(0);
        app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
        want.app = app;
        CHECK(run_until(app_normal, app, 20000));
        (void)submit_request(app, 1, 1);
        want.replies = 1;
        CHECK(run_until(replies_reached, &want, 20000));
        run_for(500 * MS); /* Flushed, the idle write included. */
        statuses = app->statuses;
        world_full(true);
        (void)submit_request(app, 2, 1);
        CHECK(run_until(app_waiting, app, 20000));
        vsr_io_replica_status(app->replica, NULL, &store);
        CHECK(store.waiting == ENOSPC && store.error == 0);
        CHECK(app->statuses == statuses + 1);
        run_for(10000 * MS);
        CHECK(app->statuses == statuses + 1 + core && app_waiting(app));
        CHECK(app->status.waiting == (core != 0 ? VSR_WAITING_STORE : 0));
        CHECK(app->status.state == VSR_STATE_NORMAL);
        CHECK(app->replies == 2 && app->replies_ok == 2 - core);
        CHECK(core == 0 || app->last_reply_status == VSR_REPLY_BUSY);
        world_full(false);
        while (app->replica->store.waiting != 0) {
            CHECK(app->statuses == statuses + 1 + core);
            CHECK(run_round());
        }
        CHECK(app->statuses == statuses + 2 + core);
        if (core != 0) {
            while (app->status.waiting != 0) {
                CHECK(run_round());
            }
            (void)submit_request(app, 2, 1);
            want.replies = 3;
            CHECK(run_until(replies_reached, &want, 20000));
        }
        CHECK(app->statuses == statuses + 2 + 2 * core);
        CHECK(app->status.waiting == 0);
        CHECK(app->replies_ok == 2);
        vsr_io_replica_status(app->replica, NULL, &store);
        CHECK(store.waiting == 0 && store.error == 0);
        stop_app(app);
        detach_app(app);
        close_node(n);
        world.durability = VSR_DURABLE;
        world_close();
    }
}

static bool app_recovered(void *ctx)
{
    const struct app *app = ctx;

    return app->replica->store.state == VSR_IO_STORE_READY;
}

/* A STOP while a running store waits for its disk: what failed is tried once
 * more at once, whatever is left of the delay. When that works the replica
 * detaches with nothing lost; when it doesn't the store fails, and the replica
 * detaches all the same. */
static void test_stop_running_store_waits(void)
{
    for (uint32_t variant = 0; variant < 4; ++variant) {
        bool works = (variant & 1) != 0;
        struct node *n;
        struct app *app;
        struct replies_at_least want;
        struct vsr_io_store_status store;
        uint64_t readable;
        uint64_t stopped_at;

        world_open(1, 61 + variant);
        world.durability = variant < 2 ? VSR_DURABLE : VSR_REPLICATED;
        n = node_open(0);
        app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
        want.app = app;
        want.replies = 1;
        CHECK(run_until(app_normal, app, 20000));
        (void)submit_request(app, 1, 1);
        CHECK(run_until(replies_reached, &want, 20000));
        run_for(500 * MS);
        world_full(true);
        (void)submit_request(app, 2, 1);
        CHECK(run_until(app_waiting, app, 20000));
        run_for(3000 * MS); /* The delays are a second long now. */
        while (app->replica->store.waits[VSR_IO_STORE_WAIT_WRITE].deadline <
               n->ex.ops->now(n->ex.ctx) + 900 * MS) {
            CHECK(run_round());
        }
        vsr_io_replica_status(app->replica, NULL, &store);
        readable = store.readable;
        if (works) {
            world_full(false);
        }
        stopped_at = n->ex.ops->now(n->ex.ctx);
        core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
        vsr_io_wake(n->io);
        CHECK(run_until(app_stopped, app, 20000));
        CHECK(run_until(app_detached, app, 20000));
        CHECK(n->ex.ops->now(n->ex.ctx) < stopped_at + 500 * MS);
        app->attached = false;
        CHECK(app->replica->store.error == (works ? 0 : -ENOSPC));
        CHECK(vsr_deinit(vsr_io_replica_core(app->replica)) == VSR_OK);
        world_full(false);
        app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_RECOVER);
        vsr_io_wake(n->io);
        CHECK(run_until(app_recovered, app, 20000));
        vsr_io_replica_status(app->replica, NULL, &store);
        CHECK(!works || store.readable >= readable);
        stop_app(app);
        detach_app(app);
        close_node(n);
        world.durability = VSR_DURABLE;
        world_close();
    }
}

/* -------------------------------------------------------------------------
 * Tests: the application's image of a recovered checkpoint
 * (docs/design/io/store-open.md, "The application's image")
 * ---------------------------------------------------------------------- */

/* A group of one that commits, checkpoints, and commits `after` more; its
 * checkpoint's op. */
static uint64_t image_log(struct node *n, uint32_t after)
{
    struct app *app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    struct replies_at_least want = {app, 4};
    struct vsr_status core;
    uint32_t tries = 0;

    CHECK(run_until(app_normal, app, 20000));
    for (uint64_t i = 1; i <= 4; ++i) {
        submit_request(app, i, 1);
    }
    CHECK(run_until(replies_reached, &want, 20000));
    do {
        core_event(app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        run_for(50 * MS);
        vsr_io_replica_status(app->replica, &core, NULL);
    } while (core.checkpoint_op == 0 && ++tries < 20);
    CHECK(core.checkpoint_op != 0);
    for (uint64_t i = 1; i <= after; ++i) {
        submit_request(app, i, 2);
        want.replies++;
    }
    CHECK(run_until(replies_reached, &want, 20000));
    stop_app(app);
    detach_app(app);
    return core.checkpoint_op;
}

static bool install_held(void *ctx)
{
    return ((const struct app *)ctx)->held_install != 0;
}

/* The engine answered the core's INSTALL, or the caller did. */
static bool core_failed(void *ctx)
{
    return ((const struct app *)ctx)->status.failure.code != VSR_FAILURE_NONE;
}

/* A RECOVER of that log, from outside the loop. */
static struct app *image_start(struct node *n)
{
    struct app *app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_RECOVER);

    vsr_io_wake(n->io);
    return app;
}

/* The same, with the early INSTALL out. */
static struct app *image_out(struct node *n)
{
    struct app *app = image_start(n);

    app->hold_install = true;
    CHECK(run_until(install_held, app, 20000));
    app->hold_install = false;
    return app;
}

static void image_end(struct app *app, int32_t status)
{
    complete_op(app, app->held_install, status);
    app->held_install = 0;
}

/* The INSTALL comes before the row, is the one the core issues first, and is
 * the only one the application sees. */
static void test_image_order(void)
{
    /* Nothing after the checkpoint; entries to apply; and the engine made to
     * forget the answer, which lets the core's own INSTALL through. */
    for (uint32_t variant = 0; variant < 3; ++variant) {
        struct node *n;
        struct app *app;
        struct vsr_io_replica *rep;
        struct vsr_snapshot_task early;
        struct vsr_id early_id;
        struct vsr_io_store_status store;
        struct vsr_status core;
        uint64_t checkpoint_op;

        world_open(1, 51 + variant);
        n = node_open(0);
        checkpoint_op = image_log(n, variant == 1 ? 2 : 0);
        n->wrap.clients_opens = 0;
        n->wrap.changes = 0;
        app = image_out(n);
        rep = app->replica;
        early = app->task;
        early_id = app->task_id;
        CHECK(app->installed.arg == 0);
        CHECK(app->held_install == rep->store.recovery.load_op);
        CHECK(early.checkpoint != NULL && early.op == checkpoint_op &&
              early.checkpoint->op == checkpoint_op);
        CHECK(early.sequence == rep->store.recovery.sequence &&
              early.sequence != 0);
        CHECK(early.peer == 0 && early.basis == NULL);
        /* Nothing goes on meanwhile. */
        run_for(200 * MS);
        CHECK(n->wrap.clients_opens == 0 && n->wrap.changes == 0);
        CHECK(app->installs == 1 && app->after_install == 0);
        CHECK(rep->store.state == VSR_IO_STORE_RECOVERING);
        vsr_io_replica_status(rep, &core, NULL);
        CHECK(core.stored_sequence == 0 && core.outstanding_ops == 1);
        image_end(app, VSR_IO_OK);
        if (variant == 2) {
            submit_pending(n);
            rep->store.image_state = 0;
        }
        CHECK(run_until(app_normal, app, 20000));
        CHECK(n->wrap.clients_opens == 1 && n->wrap.changes > 0);
        vsr_io_replica_status(rep, &core, &store);
        CHECK(core.checkpoint_op == checkpoint_op);
        CHECK(store.damaged == VSR_IO_STORE_NOT_DAMAGED);
        if (variant == 2) {
            CHECK(app->installs == 2);
            CHECK(app->task.op == early.op &&
                  app->task.sequence == early.sequence &&
                  app->task.peer == early.peer &&
                  app->task.basis == early.basis);
            CHECK(app->task_id.hi == early_id.hi &&
                  app->task_id.lo == early_id.lo);
        } else {
            run_for(50 * MS);
            CHECK(app->installs == 1);
            CHECK(app->after_install ==
                  (variant == 1 ? VSR_OP_APPLY + 1u : 0u));
            CHECK(app->applied_entries == (variant == 1 ? 2u : 0u));
        }
        stop_app(app);
        check_idle_replica(app);
        detach_app(app);
        close_node(n);
        world_close();
    }
}

/* An image that is missing or damaged sets the log aside, and the core starts
 * from nothing. A group of one has nobody to recover from, so its core issues
 * no INSTALL; a crafted one, of no checkpoint or of the one whose image was
 * bad, reaches the caller (tests/integration/snapshots.c has the core's). */
static void test_image_damaged(void)
{
    static const int32_t statuses[] = {VSR_IO_CORRUPT, VSR_IO_NOT_FOUND};

    for (uint32_t variant = 0; variant < 2; ++variant) {
        static struct vsr_checkpoint again;
        static struct vsr_snapshot_task tasks[2];
        struct node *n;
        struct app *app;
        struct vsr_io_store_status store;
        struct vsr_status core;
        struct vsr_op op;

        world_open(1, 55 + variant);
        n = node_open(0);
        (void)image_log(n, 2);
        app = image_out(n);
        memset(&again, 0, sizeof(again));
        again.id = app->task_id;
        image_end(app, statuses[variant]);
        run_for(500 * MS);
        vsr_io_replica_status(app->replica, &core, &store);
        CHECK(store.damaged == VSR_IO_STORE_DAMAGED_IMAGE);
        CHECK(store.aside_files == 2 && store.error == 0);
        CHECK(core.failure.code == VSR_FAILURE_NONE);
        CHECK(core.state == VSR_STATE_RECOVERING);
        CHECK(app->installs == 1 && app->after_install == 0);
        CHECK(n->io->forwarded_count == 0);
        memset(tasks, 0, sizeof(tasks));
        tasks[variant].checkpoint = &again;
        for (uint32_t i = 0; i < 2; ++i) {
            op = make_op(VSR_OP_SNAPSHOT_INSTALL, 12345 + i, &tasks[i], 0);
            route(app, &op, 1);
            CHECK(n->io->forwarded_count == i + 1);
        }
        world_close();
    }
}

/* Any other status says nothing of the image: the core hears it as the answer
 * to its INSTALL, and no file moves. */
static void test_image_failed(void)
{
    static const int32_t statuses[] = {VSR_IO_FAILED, VSR_IO_RETRY,
                                       VSR_IO_CANCELLED, VSR_IO_REFUSED};

    for (uint32_t variant = 0; variant < 4; ++variant) {
        struct node *n;
        struct app *app;
        struct vsr_io_store_status store;
        struct vsr_status core;
        uint64_t checkpoint_op;

        world_open(1, 57 + variant);
        n = node_open(0);
        checkpoint_op = image_log(n, 0);
        app = image_out(n);
        image_end(app, statuses[variant]);
        CHECK(run_until(core_failed, app, 20000));
        vsr_io_replica_status(app->replica, &core, &store);
        CHECK(core.failure.code == VSR_FAILURE_APPLICATION);
        CHECK(core.failure.operation_type == VSR_OP_SNAPSHOT_INSTALL);
        CHECK(core.checkpoint_op == checkpoint_op);
        CHECK(store.damaged == VSR_IO_STORE_NOT_DAMAGED);
        CHECK(store.aside_files == 0);
        CHECK(app->installs == 1);
        stop_app(app);
        detach_app(app);
        /* The files are where they were: the next start recovers them. */
        app = image_start(n);
        CHECK(run_until(app_normal, app, 20000));
        vsr_io_replica_status(app->replica, &core, &store);
        CHECK(core.checkpoint_op == checkpoint_op);
        CHECK(store.aside_files == 0 && app->installs == 1);
        stop_app(app);
        detach_app(app);
        close_node(n);
        world_close();
    }
}

/* The node's machine goes, with the engine's memory abandoned, and comes back:
 * what was synced is on its disk. */
static struct node *node_reopen(struct node *n)
{
    vsr_sim_crash(world.sim, n->index);
    CHECK(vsr_sim_restart(world.sim, n->index).ops != NULL);
    n->registered = false;
    return node_open(n->index);
}

/* A replica whose core never steps, over what the directory holds: the status
 * of a crafted RECOVERY load. `image` says whether an INSTALL is to come
 * first, which is answered OK. */
static struct app *seam_open(struct node *n, uint32_t mode, bool image,
                             int32_t status)
{
    static struct vsr_store_read recovery;
    uint64_t id = mode == VSR_START_JOIN ? 2 : 1; /* No member yet. */
    struct app *app = app_attach(n, 0, cluster_of(1), id, 1, mode);
    struct vsr_io_store *store = &app->replica->store;
    struct vsr_op op;

    memset(&recovery, 0, sizeof(recovery));
    recovery.type = VSR_LOAD_RECOVERY;
    recovery.max_count = 1;
    op = make_op(VSR_OP_LOAD, 1, &recovery, 0);
    route(app, &op, 1);
    for (uint32_t i = 0; image && !vsr_io_store_image_wanted(store); ++i) {
        CHECK(i < 2000);
        pump(n);
    }
    if (image) {
        vsr_io_store_image_install(store, &op);
        CHECK(op.id == 1 &&
              vsr_io_store_image_done(store, VSR_IO_OK) == VSR_OK);
    }
    (void)take_completion(n, app->replica, 1, status);
    CHECK(store->state == VSR_IO_STORE_READY);
    CHECK(!vsr_io_store_image_wanted(store));
    CHECK(n->io->forwarded_count == 0);
    return app;
}

static void seam_store(struct app *app, const struct vsr_store *transaction)
{
    struct vsr_op ops[2];

    ops[0] = make_op(VSR_OP_STORE, 2, transaction, 0);
    ops[1] = make_op(VSR_OP_SYNC, 3, NULL, transaction->sequence);
    route(app, ops, 2);
    CHECK(take_completion(app->node, app->replica, 2, VSR_IO_OK) ==
          VSR_IO_INDEX_NONE);
    CHECK(take_completion(app->node, app->replica, 3, VSR_IO_OK) ==
          VSR_IO_INDEX_NONE);
}

/* An INSTALL of the store's checkpoint, or of none, as the core issues it:
 * whether it reached the caller. */
static bool install_forwarded(struct app *app, uint64_t id)
{
    static struct vsr_snapshot_task task;
    const struct vsr_io_store *store = &app->replica->store;
    uint32_t before = app->node->io->forwarded_count;
    struct vsr_op op = make_op(VSR_OP_SNAPSHOT_INSTALL, id, &task, 0);

    memset(&task, 0, sizeof(task));
    if (store->anchor.id.hi != 0 || store->anchor.id.lo != 0) {
        task.op = store->anchor.op;
        task.checkpoint = &store->anchor;
    }
    route(app, &op, 1);
    return app->node->io->forwarded_count == before + 1;
}

/* The starts without an early INSTALL, where the core's goes to the caller. */
static void test_image_none(void)
{
    enum { WITNESS, RETIRED, NO_CHECKPOINT, NO_RECORD, NEW, JOIN, KINDS };

    for (uint32_t kind = 0; kind < KINDS; ++kind) {
        const bool log = kind != NO_RECORD && kind != NEW && kind != JOIN;
        struct node *n;
        struct app *app;
        uint32_t mode = kind == NEW    ? VSR_START_NEW
                        : kind == JOIN ? VSR_START_JOIN
                                       : VSR_START_RECOVER;

        world_open(1, 61 + kind);
        n = node_open(0);
        if (kind == WITNESS || kind == RETIRED) {
            /* The checkpoint's row, with another role or state. */
            (void)image_log(n, 0);
            app = seam_open(n, VSR_START_RECOVER, true, VSR_IO_OK);
            (void)txn_identity(app);
            txns[1].hard = app->replica->store.hard;
            txns[1].epoch.boundary = txns[1].hard.epoch->boundary;
            txns[1].hard.epoch = &txns[1].epoch;
            txns[1].store.sequence = app->replica->store.readable + 1;
            txns[1].store.changes = &txns[1].changes[1];
            txns[1].store.count = 1;
            if (kind == RETIRED) {
                txns[1].hard.state = VSR_HARD_RETIRED;
            } else {
                txns[1].hard.role = VSR_MEMBER_WITNESS;
            }
            seam_store(app, &txns[1].store);
            n = node_reopen(n);
        } else if (kind == NO_CHECKPOINT || kind == NO_RECORD) {
            app = seam_open(n, VSR_START_NEW, false, VSR_IO_NOT_FOUND);
            if (kind == NO_CHECKPOINT) {
                seam_store(app, txn_identity(app));
            }
            n = node_reopen(n);
        }
        app = seam_open(n, mode, false, log ? VSR_IO_OK : VSR_IO_NOT_FOUND);
        CHECK((app->replica->store.anchor.id.hi != 0 ||
               app->replica->store.anchor.id.lo != 0) ==
              (kind == WITNESS || kind == RETIRED));
        CHECK(install_forwarded(app, 9));
        world_close();
    }
}

static bool app_retired(void *ctx)
{
    const struct app *app = ctx;

    return app->statuses > 0 && app->status.state == VSR_STATE_RETIRED;
}

/* A replica that a later epoch left out retired in phase TRANSFERRING, with that
 * epoch's boundary past its commitment. A restart ends there again, and brings
 * the application nothing to install. */
static void test_image_left_out(void)
{
    const struct vsr_member stranger = {2, VSR_MEMBER_FULL, 0};
    const struct vsr_membership current = {2, &stranger, 1, 0};
    const struct vsr_membership previous = {1, &stranger, 1, 0};
    struct node *n;
    struct app *app;
    struct txn *t = &txns[1];

    world_open(1, 72);
    n = node_open(0);
    (void)image_log(n, 0);
    app = seam_open(n, VSR_START_RECOVER, true, VSR_IO_OK);
    (void)txn_identity(app);
    t->hard = app->replica->store.hard;
    t->hard.state = VSR_HARD_RETIRED;
    t->hard.view = t->hard.last_normal_view = 0;
    t->hard.epoch = &t->epoch;
    t->epoch = (struct vsr_epoch){&current, &previous, t->hard.committed + 5,
                                  VSR_EPOCH_TRANSFERRING, 0};
    t->store.sequence = app->replica->store.readable + 1;
    t->store.changes = &t->changes[1];
    t->store.count = 1;
    seam_store(app, &t->store);
    n = node_reopen(n);

    app = image_start(n);
    app->hold_install = true;
    CHECK(run_until(app_retired, app, 20000));
    run_for(50 * MS);
    CHECK(app_retired(app) && app->held_install == 0);
    CHECK(app->status.failure.code == VSR_FAILURE_NONE);
    CHECK(app->status.epoch == 2 &&
          app->status.transition_op == t->hard.committed + 5);
    world_close();
}

/* The answer serves the core's first INSTALL and no other, nor one after an
 * APPLY. */
static void test_image_once(void)
{
    for (uint32_t applied = 0; applied < 2; ++applied) {
        static struct vsr_apply apply;
        struct node *n;
        struct app *app;

        world_open(1, 67 + applied);
        n = node_open(0);
        (void)image_log(n, 0);
        app = seam_open(n, VSR_START_RECOVER, true, VSR_IO_OK);
        if (applied != 0) {
            struct vsr_op op = make_op(VSR_OP_APPLY, 8, &apply, 0);

            route(app, &op, 1);
            CHECK(n->io->forwarded_count == 1);
        } else {
            CHECK(!install_forwarded(app, 9));
            CHECK(take_completion(n, app->replica, 9, VSR_IO_OK) ==
                  VSR_IO_INDEX_NONE);
        }
        CHECK(install_forwarded(app, 10));
        CHECK(install_forwarded(app, 11));
        world_close();
    }
}

static int submit_complete(struct app *app, uint64_t id, int32_t status,
                           const void *data, uint64_t lease)
{
    struct vsr_io_event event;
    uint32_t consumed = 9;
    int rc;

    memset(&event, 0, sizeof(event));
    event.replica = app->replica;
    event.kind = VSR_IO_EVENT_CORE;
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = id;
    event.event.status = status;
    event.event.data = data;
    event.event.lease = lease;
    rc = PURE(app->node, vsr_io_submit(app->node->io, &event, 1, &consumed));
    CHECK(consumed == (rc == VSR_OK ? 1u : 0u));
    return rc;
}

/* The caller's completion of the early INSTALL: its id is good once, from the
 * time the op is out, without data or a lease. The core's RECOVERY load, which
 * has the same id, never sees one. */
static void test_image_completion(void)
{
    static const int32_t statuses[] = {VSR_IO_OK, VSR_IO_NOT_FOUND,
                                       VSR_IO_FAILED};
    struct node *n;
    struct app *app;
    struct vsr_io_replica *rep;
    uint64_t id;
    uint64_t rejected;
    uint32_t data = 0;

    world_open(1, 69);
    n = node_open(0);
    (void)image_log(n, 1);
    app = image_start(n);
    rep = app->replica;
    app->hold_install = true;
    while (rep->store.state != VSR_IO_STORE_RECOVERING) {
        CHECK(run_round());
    }
    /* The load is out, the INSTALL isn't. */
    CHECK(app->held_install == 0);
    id = rep->store.recovery.load_op;
    CHECK(submit_complete(app, id, VSR_IO_NOT_FOUND, NULL, 0) == VSR_EINVAL);
    CHECK(run_until(install_held, app, 20000));
    CHECK(app->held_install == id);
    CHECK(submit_complete(app, id, VSR_IO_OK, &data, 77) == VSR_EINVAL);
    CHECK(submit_complete(app, id, VSR_IO_OK, &data, 0) == VSR_EINVAL);
    CHECK(submit_complete(app, id, VSR_IO_OK, NULL, 77) == VSR_EINVAL);
    CHECK(submit_complete(app, id, -1, NULL, 0) == VSR_EINVAL);
    CHECK(submit_complete(app, id, VSR_IO_REFUSED + 1, NULL, 0) == VSR_EINVAL);
    /* An id nobody knows goes the way of any other: the core refuses it. */
    rejected = rep->rejected;
    CHECK(submit_complete(app, id + 1000, VSR_IO_NOT_FOUND, NULL, 0) == VSR_OK);
    vsr_io_wake(n->io);
    run_for(10 * MS);
    CHECK(rep->rejected == rejected + 1);
    CHECK(rep->store.state == VSR_IO_STORE_RECOVERING &&
          rep->store.damaged == VSR_IO_STORE_NOT_DAMAGED);
    CHECK(submit_complete(app, id, VSR_IO_OK, NULL, 0) == VSR_OK);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(submit_complete(app, id, statuses[i], NULL, 0) == VSR_EINVAL);
    }
    vsr_io_wake(n->io);
    CHECK(run_until(app_normal, app, 20000));
    CHECK(submit_complete(app, id, VSR_IO_OK, NULL, 0) == VSR_EINVAL);
    CHECK(rep->rejected == rejected + 1 && app->installs == 1);
    stop_app(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* A STOP while the INSTALL is out: the replica waits for the caller, whatever
 * it answers, then gets to STOPPED and detaches. */
static void test_image_stop(void)
{
    static const int32_t statuses[] = {VSR_IO_OK, VSR_IO_CORRUPT,
                                       VSR_IO_FAILED};

    for (uint32_t variant = 0; variant < 3; ++variant) {
        struct node *n;
        struct app *app;

        world_open(1, 70 + variant);
        n = node_open(0);
        (void)image_log(n, 1);
        app = image_out(n);
        core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
        run_for(200 * MS);
        CHECK(!app_stopped(app) && vsr_io_detach(app->replica) == VSR_EBUSY);
        CHECK(app->replica->store.state == VSR_IO_STORE_RECOVERING);
        image_end(app, statuses[variant]);
        CHECK(run_until(app_stopped, app, 20000));
        CHECK(app->installs == 1 && app->after_install == 0);
        CHECK(run_until(app_detached, app, 20000));
        app->attached = false;
        CHECK(vsr_deinit(vsr_io_replica_core(app->replica)) == VSR_OK);
        close_node(n);
        world_close();
    }
}

/* -------------------------------------------------------------------------
 * Tests: several engines
 * ---------------------------------------------------------------------- */

/* Every node knows every other and authorizes replica j + 1 of `cluster`
 * as node j + 1. */
static void mesh(uint32_t nodes, struct vsr_id cluster)
{
    for (uint32_t i = 0; i < nodes; ++i) {
        struct node *n = &world.node[i];

        for (uint32_t j = 0; j < nodes; ++j) {
            struct vsr_io_address address = node_address(j);

            if (j != i) {
                CHECK(PURE(n, vsr_io_node_set(n->io, j + 1, &address)) ==
                      VSR_OK);
            }
            if (j != i || vsr_io_links_node_index(&n->io->links, j + 1) !=
                              VSR_IO_INDEX_NONE) {
                CHECK(PURE(n, vsr_io_authorize(n->io, cluster, j + 1, j + 1)) ==
                      VSR_OK);
            }
        }
    }
}

/* As `pump`, with the links' own poll, which dials and retries. */
static void pump_links(struct node *n)
{
    uint64_t now = n->ex.ops->now(n->ex.ctx);

    PURE_VOID(n, vsr_io_links_poll(n->io, now));
    pump(n);
}

/* Sends `count` MESSAGEs from node 1 to the replica of node 0, which never
 * polls meanwhile: what its links got waits in its queue, or at its link. */
static void send_messages(struct app *to, uint32_t count)
{
    struct vsr_message message;
    struct node *n = node_open(1);
    struct app *from;

    mesh(2, to->options.core.cluster);
    from = app_attach(n, 0, to->options.core.cluster, 2, 3, VSR_START_NEW);
    memset(&message, 0, sizeof(message));
    message.cluster = to->options.core.cluster;
    message.from = 2;
    message.type = VSR_MSG_PREPARE_OK;
    for (uint64_t op = 1; op <= count; ++op) {
        uint64_t sent = n->io->stats.messages_sent;

        CHECK(vsr_io_links_send(n->io, from->replica->index, op, &message, 1) ==
              VSR_OK);
        for (uint32_t i = 0; n->io->stats.messages_sent == sent; ++i) {
            CHECK(i < 2000);
            pump_links(n);
            pump(to->node);
        }
        CHECK(take_completion(n, from->replica, op, VSR_IO_OK) ==
              VSR_IO_INDEX_NONE);
    }
    for (uint32_t i = 0; i < 100; ++i) {
        pump(to->node);
    }
}

/* At most `events` MESSAGEs wait for the core, so a LOAD finds a region
 * whatever came in (decisions/message-and-load-leases). The link keeps the
 * bytes of the rest, and the poll that consumed a queued one says MORE, for the
 * next one to deliver them: no RELEASE and no receive has to come first. */
static void test_queued_messages(void)
{
    struct node *n;
    struct app *app;
    struct vsr_store_read read = client_read(2, 1);
    struct vsr_io_op ops[OPS];
    uint32_t count = 0;
    uint32_t flags = 0;
    uint64_t now;

    world_open(2, 34);
    n = node_open(0);
    app = seam_replica(n, 3);
    send_messages(app, EVENTS + 4);
    CHECK(app->replica->messages_count == EVENTS);
    for (uint64_t op = 1; op <= core_limits.input_leases; ++op) {
        struct vsr_op load = make_op(VSR_OP_LOAD, op, &read, 0);

        route(app, &load, 1);
        CHECK(take_completion(n, app->replica, op, VSR_IO_OK) !=
              VSR_IO_INDEX_NONE);
    }
    CHECK(app->replica->leases_free == 0);
    world_close();

    world_open(2, 35);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    send_messages(app, EVENTS + 4);
    CHECK(app->replica->messages_count == EVENTS);
    CHECK(app->replica->messages_head == 0);
    now = n->ex.ops->now(n->ex.ctx);
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0 && app->replica->messages_head == EVENTS);
    CHECK(flags == VSR_IO_POLL_MORE);
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0 && app->replica->messages_head == EVENTS + 4);
    CHECK(app->replica->messages_count == 0 && flags == 0);
    world_close();
}

struct group {
    uint32_t count;
    struct app *apps[NODES];
};

static bool group_normal(void *ctx)
{
    const struct group *g = ctx;
    uint64_t view = 0;

    for (uint32_t i = 0; i < g->count; ++i) {
        const struct app *app = g->apps[i];

        if (app->statuses == 0 || app->status.state != VSR_STATE_NORMAL ||
            app->status.primary == 0) {
            return false;
        }
        if (i > 0 && app->status.view != view) {
            return false;
        }
        view = app->status.view;
    }
    return true;
}

static struct app *group_primary(const struct group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i]->status.primary == g->apps[i]->options.core.replica &&
            g->apps[i]->status.state == VSR_STATE_NORMAL) {
            return g->apps[i];
        }
    }
    return NULL;
}

static struct group group_open(uint32_t nodes, struct vsr_id cluster)
{
    struct group g;

    memset(&g, 0, sizeof(g));
    for (uint32_t i = 0; i < nodes; ++i) {
        node_open(i);
    }
    mesh(nodes, cluster);
    g.count = nodes;
    for (uint32_t i = 0; i < nodes; ++i) {
        g.apps[i] =
            app_attach(&world.node[i], 0, cluster, i + 1, nodes, VSR_START_NEW);
    }
    CHECK(run_until(group_normal, &g, 200000));
    return g;
}

static void dump_node(const struct node *n)
{
    const struct vsr_io *io = n->io;

    fprintf(stderr, "node %u: state %u slots %u/%u streams %u\n", n->index,
            io->state, io->slots.free_count, io->slots.count,
            io->streams.active);
    for (uint32_t i = 0; i < io->slots.count; ++i) {
        const struct vsr_io_slot *slot = &io->slots.slots[i];

        if (slot->kind != VSR_IO_SLOT_FREE) {
            fprintf(stderr, "  slot %u kind %u owner %u sub %u expected %u\n",
                    i, slot->kind, slot->owner, slot->sub, slot->expected);
        }
    }
    for (uint32_t i = 0; i < io->links.links_count; ++i) {
        const struct vsr_io_link *link = &io->links.links[i];

        if (link->state != VSR_IO_LINK_FREE) {
            fprintf(stderr,
                    "  link %u state %u stage %u torn %d recv %u shut %u\n", i,
                    link->state, link->stage, link->torn_down, link->recv_slot,
                    link->shutdown_slot);
        }
    }
    for (uint32_t i = 0; i < io->options.listen_count; ++i) {
        fprintf(stderr, "  listener %u state %u\n", i,
                io->links.listener_table[i].state);
    }
}

static void group_close(struct group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        core_event(g->apps[i], VSR_EVENT_STOP, 0, 0, NULL, 0);
    }
    for (uint32_t i = 0; i < g->count; ++i) {
        CHECK(run_until(app_stopped, g->apps[i], 200000));
    }
    for (uint32_t i = 0; i < g->count; ++i) {
        detach_app(g->apps[i]);
    }
    for (uint32_t i = 0; i < g->count; ++i) {
        close_io(&world.node[i]);
    }
    for (uint32_t i = 0; i < g->count; ++i) {
        if (!run_until(node_closed, &world.node[i], 200000)) {
            dump_node(&world.node[i]);
        }
        CHECK(node_closed(&world.node[i]));
        CHECK(vsr_io_deinit(world.node[i].io) == VSR_OK);
        world.node[i].open = false;
    }
}

/* A group of three over three engines: SENDs routed to the links,
 * MESSAGEs delivered under engine leases and released by the core,
 * replies at the primary; STOP everywhere and the engines close with
 * their links established. */
static void test_group(void)
{
    struct group g;
    struct app *primary;
    struct vsr_io_stats stats;
    struct replies_at_least want;
    struct vsr_io_node_status status;

    world_open(3, 10);
    g = group_open(3, cluster_of(3));
    primary = group_primary(&g);
    CHECK(primary != NULL);
    want.app = primary;
    for (uint64_t number = 1; number <= 3; ++number) {
        /* One outstanding request per incarnation. */
        for (uint64_t client = 1; client <= 3; ++client) {
            submit_request(primary, client, number);
        }
        want.replies = 3 * number;
        CHECK(run_until(replies_reached, &want, 200000));
    }
    CHECK(primary->replies_ok == 9);
    run_for(100 * MS);
    for (uint32_t i = 0; i < 3; ++i) {
        struct vsr_status core;

        vsr_io_get_stats(world.node[i].io, &stats);
        CHECK(stats.links >= 2);
        CHECK(stats.messages_sent > 0 && stats.bytes_received > 0);
        CHECK(stats.frames_rejected == 0);
        vsr_io_replica_status(g.apps[i]->replica, &core, NULL);
        CHECK(core.committed >= 9);
        CHECK(PURE((&world.node[i]),
                   vsr_io_node_status(world.node[i].io, i == 0 ? 2 : 1,
                                      &status)) == VSR_OK);
        CHECK(status.state == VSR_IO_NODE_LINKED);
        CHECK(status.last_received_ns > 0);
        CHECK(g.apps[i]->applied_entries >= 9);
    }
    group_close(&g);
    world_close();
}

/* CHECKPOINT: the core's CAPTURE goes to the snapshot module, which writes
 * the clients file (CLIENTS records), forwards the op with the id in its
 * template and completes to the core with the checkpoint under an engine
 * lease once the caller completed; the caller's lease comes back at once,
 * the engine's when the core releases it. */
static void test_capture(void)
{
    struct node *n;
    struct app *app;
    struct vsr_io_replica *rep;
    struct replies_at_least want;
    struct vsr_status core;
    uint32_t tries = 0;

    world_open(1, 11);
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    rep = app->replica;
    CHECK(run_until(app_normal, app, 20000));
    for (uint64_t i = 1; i <= 4; ++i) {
        submit_request(app, i, 1);
    }
    want.app = app;
    want.replies = 4;
    CHECK(run_until(replies_reached, &want, 20000));
    do {
        core_event(app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        run_for(50 * MS);
        vsr_io_replica_status(rep, &core, NULL);
    } while (core.checkpoint_op == 0 && ++tries < 20);
    CHECK(app->captures >= 1);
    CHECK(core.checkpoint_op >= 1);
    CHECK(rep->store.last_capture.hi != 0 || rep->store.last_capture.lo != 0);
    run_for(50 * MS);
    CHECK(rep->snapshots.capture == VSR_IO_INDEX_NONE);
    /* The caller's checkpoint lease came back at once; after the
     * checkpoint the replica still serves. */
    submit_request(app, 1, 2);
    want.replies = 5;
    CHECK(run_until(replies_reached, &want, 20000));
    stop_app(app);
    check_idle_replica(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* The second replica of an engine at the minimum file_slots opens while
 * the first holds its capture's file and every other slot the others may
 * take is in use: RUNNING, never waiting ENFILE. */
static bool running_without_enfile(void *ctx)
{
    const struct app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.waiting != ENFILE);
    return app->replica->state == VSR_IO_REPLICA_RUNNING && app->statuses > 0 &&
           app->status.state == VSR_STATE_NORMAL;
}

/* Of file_slots, 2 * replicas are the stores' (docs/design/io/engine.md,
 * "Engine file slots"), so snapshot files, listeners, links and streams
 * can't leave an attaching store waiting without end: the case two
 * replicas at the minimum used to fail. */
static void test_store_slots_set_aside(void)
{
    struct vsr_io_options options;
    struct node *n = &world.node[0];
    struct replies_at_least want;
    struct vsr_status core;
    uint32_t held[FILE_SLOTS];
    uint32_t count = 0;
    uint32_t kept = 0;
    uint32_t tries = 0;
    struct app *first;
    struct app *second;

    world_open(1, 17);
    node_executor(n);
    options = engine_options(n);
    /* The minimum: per replica two, the listener, links and streams. */
    options.limits.file_slots = 2 * REPLICAS + 1 + LINKS + STREAMS;
    n = node_open_with(0, &options);
    first = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, first, 20000));
    for (uint64_t i = 1; i <= 4; ++i) {
        submit_request(first, i, 1);
    }
    want.app = first;
    want.replies = 4;
    CHECK(run_until(replies_reached, &want, 20000));
    do {
        core_event(first, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        run_for(50 * MS);
        vsr_io_replica_status(first->replica, &core, NULL);
    } while (core.checkpoint_op == 0 && ++tries < 20);
    CHECK(core.checkpoint_op >= 1);
    run_for(50 * MS);
    for (uint32_t i = 0; i < first->replica->snapshots.count; ++i) {
        kept += first->replica->snapshots.entries[i].file_slot >= 0 ? 1 : 0;
    }
    CHECK(kept >= 1);
    /* Every slot left to the others, as links and streams would take them. */
    while ((held[count] = vsr_io_engine_slot_alloc(n->io)) !=
           VSR_IO_INDEX_NONE) {
        count++;
    }
    CHECK(count > 0);
    second = app_attach(n, 1, cluster_of(2), 1, 1, VSR_START_NEW);
    CHECK(run_until(running_without_enfile, second, 20000));
    CHECK(second->replica->store.dir_slot != VSR_IO_INDEX_NONE);
    CHECK(second->replica->store.log_slot >= 0);
    while (count > 0) {
        vsr_io_engine_slot_free(n->io, held[--count]);
    }
    stop_app(first);
    stop_app(second);
    detach_app(first);
    detach_app(second);
    close_node(n);
    world_close();
}

/* The caller's own file, through its executor with its owner tag. */
static int caller_record(struct node *n, struct vsr_io_sqe *sqe)
{
    sqe->user_data = VSR_IO_USER_DATA(APP_OWNER, 0xF11E);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqe, 1, NULL, 0, 0, 0) == 0);
    for (uint32_t i = 0; i < 100000; ++i) {
        struct vsr_io_cqe cqe;

        if (n->ex.ops->reap(n->ex.ctx, &cqe, 1) == 1) {
            CHECK(cqe.user_data == sqe->user_data);
            return cqe.result;
        }
        (void)vsr_sim_advance(world.sim);
    }
    CHECK(false);
    return -1;
}

#define CALLER_SLOT (FILE_SLOT_BASE + FILE_SLOTS + 1u)
#define STREAM_FILE_BYTES 5000u

static unsigned char stream_file[STREAM_FILE_BYTES];
static unsigned char stream_buffer[3000];

/* A file of known bytes behind a caller slot of node n. */
static void caller_file(struct node *n)
{
    struct vsr_io_sqe sqe;

    for (uint32_t i = 0; i < STREAM_FILE_BYTES; ++i) {
        stream_file[i] = (unsigned char)(i * 7u + 3u);
    }
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_OPENAT;
    sqe.flags = VSR_IO_SQE_DIRECT;
    sqe.fd = VSR_SIM_ROOT;
    sqe.fd2 = (int32_t)CALLER_SLOT;
    sqe.addr = "stream-file";
    sqe.op_flags = 0102; /* O_RDWR | O_CREAT */
    sqe.length = 0644;
    CHECK(caller_record(n, &sqe) == (int)CALLER_SLOT);
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_WRITE;
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.fd = (int32_t)CALLER_SLOT;
    sqe.addr = stream_file;
    sqe.length = STREAM_FILE_BYTES;
    CHECK(caller_record(n, &sqe) == (int)STREAM_FILE_BYTES);
}

static bool stream_served(void *ctx)
{
    const struct node *n = ctx;

    return n->stream_serves > 0;
}

static bool stream_ended(void *ctx)
{
    const struct node *n = ctx;

    return n->stream_ends > 0;
}

/* A caller stream from node 0 to node 1: STREAM_OPEN at the requester,
 * STREAM_SERVE at the source completed through a rail COMPLETE, a BUFFERS
 * write and a FILE write (the chunk reads are STREAM records), CLOSE; the
 * requester's DATA ops completed through rail COMPLETEs, WRITTEN for both
 * writes and END on both sides; no RELEASE for the stream events' leases
 * (decisions/stream-op-leases). */
static void test_stream(void)
{
    struct node *a;
    struct node *b;
    struct vsr_io_address address;
    struct vsr_io_event event;
    struct vsr_io_stream_open open;
    struct vsr_io_stream_write writes[2];
    struct vsr_span span;
    static const unsigned char request[] = "fetch-me";

    world_open(2, 12);
    a = node_open(0);
    b = node_open(1);
    address = node_address(1);
    CHECK(PURE(a, vsr_io_node_set(a->io, 2, &address)) == VSR_OK);
    address = node_address(0);
    CHECK(PURE(b, vsr_io_node_set(b->io, 1, &address)) == VSR_OK);
    caller_file(b);
    memset(&open, 0, sizeof(open));
    open.node = 2;
    open.request.data = request;
    open.request.size = sizeof(request);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.id = 0xC00C1E;
    event.event.data = &open;
    event.event.lease = 42;
    queue_event(a, &event);
    CHECK(run_until(stream_served, b, 100000));
    CHECK(b->served_handle != 0);
    for (uint32_t i = 0; i < sizeof(stream_buffer); ++i) {
        stream_buffer[i] = (unsigned char)(i + 1);
    }
    span.data = stream_buffer;
    span.size = sizeof(stream_buffer);
    memset(writes, 0, sizeof(writes));
    writes[0].stream = b->served_handle;
    writes[0].write = 1;
    writes[0].kind = VSR_IO_WRITE_BUFFERS;
    writes[0].buffers.spans = &span;
    writes[0].buffers.size = span.size;
    writes[0].buffers.count = 1;
    writes[1].stream = b->served_handle;
    writes[1].write = 2;
    writes[1].kind = VSR_IO_WRITE_FILE;
    writes[1].slot = CALLER_SLOT;
    writes[1].offset = 0;
    writes[1].length = STREAM_FILE_BYTES;
    for (uint32_t i = 0; i < 2; ++i) {
        memset(&event, 0, sizeof(event));
        event.kind = VSR_IO_EVENT_STREAM_WRITE;
        event.event.data = &writes[i];
        event.event.lease = i == 0 ? 43 : 0;
        queue_event(b, &event);
    }
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_CLOSE;
    event.event.id = b->served_handle;
    event.event.status = VSR_IO_OK;
    queue_event(b, &event);
    CHECK(run_until(stream_ended, a, 100000));
    if (a->stream_end_status != VSR_IO_OK) {
        fprintf(stderr,
                "requester END %d bytes %" PRIu64 " data %" PRIu64
                " source ends %" PRIu64 " status %d written %" PRIu64 "\n",
                a->stream_end_status, a->stream_end_bytes, a->stream_data_bytes,
                b->stream_ends, b->stream_end_status, b->stream_written);
    }
    CHECK(a->stream_end_status == VSR_IO_OK);
    CHECK(a->stream_end_bytes == sizeof(stream_buffer) + STREAM_FILE_BYTES);
    CHECK(a->stream_data_bytes == sizeof(stream_buffer) + STREAM_FILE_BYTES);
    CHECK(a->stream_data >= 2);
    CHECK(run_until(stream_ended, b, 100000));
    CHECK(b->stream_end_status == VSR_IO_OK);
    CHECK(b->stream_written == 2);
    run_for(50 * MS);
    CHECK(a->io->streams.active == 0);
    /* A second stream, and the requester's engine closes mid-way: the
     * requester's END is CANCELLED (decisions/stream-early-ends), the source's
     * RETRY. */
    a->stream_ends = b->stream_ends = b->stream_serves = 0;
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.id = 0xC00C1F;
    event.event.data = &open;
    event.event.lease = 44;
    event.event.status = 0;
    queue_event(a, &event);
    CHECK(run_until(stream_served, b, 100000));
    close_io(a);
    CHECK(run_until(stream_ended, a, 100000));
    CHECK(a->stream_end_status == VSR_IO_CANCELLED);
    CHECK(run_until(node_closed, a, 100000));
    CHECK(vsr_io_deinit(a->io) == VSR_OK);
    a->open = false;
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_CLOSE;
    event.event.id = b->served_handle;
    event.event.status = VSR_IO_OK;
    queue_event(b, &event);
    CHECK(run_until(stream_ended, b, 100000));
    CHECK(b->stream_end_status == VSR_IO_RETRY ||
          b->stream_end_status == VSR_IO_OK);
    close_node(b);
    world_close();
}

/* -------------------------------------------------------------------------
 * Tests: attach and detach on a busy engine, prepare, stale completions,
 * EXTERNAL handshakes, the ready-made loop
 * ---------------------------------------------------------------------- */

/* The slabs the rule asks for at attach: the layout minimum of an engine
 * with this many replica entries (caller_slabs 2) plus a slab for each lease
 * region of each replica (input_leases + events). */
static uint32_t slabs_for(uint32_t entries, uint32_t attached)
{
    return 2 * LINKS + STREAMS * (WINDOW + 1) + 4 * entries + 5 + 2 +
           attached * (core_limits.input_leases + EVENTS);
}

static struct node *node_open_slabs(uint32_t entries, uint32_t slabs)
{
    struct vsr_io_options options = engine_options(&world.node[0]);

    options.limits.replicas = entries;
    options.limits.buffer_regions = 1 + entries;
    options.limits.slabs = slabs;
    return node_open_with(0, &options);
}

/* decisions/lease-slabs: vsr_io_attach covers every lease region of the new
 * replica and of those attached with a slab, last of its checks: one slab
 * fewer is ELIMIT, with nothing registered, a table with no free entry is
 * EBUSY whatever the pool, and a STOPPED replica counts until it is
 * detached. */
static void test_attach_slabs(void)
{
    struct node *n;
    struct app *a;
    struct app *b;
    uint32_t updates;
    int rc;

    world_open(1, 31);
    /* One replica: its regions and nothing less. */
    n = node_open_slabs(1, slabs_for(1, 1) - 1);
    updates = n->wrap.buffer_updates;
    CHECK(app_try_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW, &rc) ==
          NULL);
    CHECK(rc == VSR_ELIMIT);
    CHECK(n->apps[0].replica == NULL && !n->apps[0].attached);
    CHECK(n->wrap.buffer_updates == updates);
    CHECK(n->io->replicas_count == 0);
    CHECK(n->io->replicas[0].state == VSR_IO_REPLICA_FREE);
    close_node(n);
    n = node_open_slabs(1, slabs_for(1, 1));
    a = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(n->io->replicas_count == 1);
    /* No free entry: EBUSY, though the pool is too small as well. */
    CHECK(app_try_attach(n, 1, cluster_of(2), 1, 1, VSR_START_NEW, &rc) ==
          NULL);
    CHECK(rc == VSR_EBUSY);
    stop_app(a);
    detach_app(a);
    close_node(n);

    /* Two entries: the second attach counts the first's regions, a STOPPED
     * first counts until it is detached. */
    n = node_open_slabs(2, slabs_for(2, 2) - 1);
    a = app_attach(n, 0, cluster_of(3), 1, 1, VSR_START_NEW);
    updates = n->wrap.buffer_updates;
    CHECK(app_try_attach(n, 1, cluster_of(4), 1, 1, VSR_START_NEW, &rc) ==
          NULL);
    CHECK(rc == VSR_ELIMIT);
    CHECK(n->apps[1].replica == NULL && n->wrap.buffer_updates == updates);
    CHECK(n->io->replicas_count == 1);
    CHECK(n->io->replicas[1].state == VSR_IO_REPLICA_FREE);
    CHECK(run_until(app_normal, a, 20000));
    stop_app(a);
    CHECK(app_try_attach(n, 1, cluster_of(4), 1, 1, VSR_START_NEW, &rc) ==
          NULL);
    CHECK(rc == VSR_ELIMIT);
    detach_app(a);
    b = app_attach(n, 1, cluster_of(4), 1, 1, VSR_START_NEW);
    CHECK(n->io->replicas_count == 1);
    CHECK(run_until(app_normal, b, 20000));
    stop_app(b);
    detach_app(b);
    close_node(n);
    /* The same pool plus one slab holds both. */
    n = node_open_slabs(2, slabs_for(2, 2));
    a = app_attach(n, 0, cluster_of(5), 1, 1, VSR_START_NEW);
    b = app_attach(n, 1, cluster_of(6), 1, 1, VSR_START_NEW);
    CHECK(n->io->replicas_count == 2);
    CHECK(run_until(app_normal, a, 20000));
    CHECK(run_until(app_normal, b, 20000));
    stop_app(a);
    stop_app(b);
    detach_app(a);
    detach_app(b);
    close_node(n);
    world_close();
}

/* decisions/lease-slabs: while a replica entry is free the ring is given
 * its least share, links + streams + 4, and the rest above the reserve and
 * the caller's share stays FREE for the leases of a replica attached later;
 * once every entry is attached the leases' share is the sum of the replicas'
 * regions and the surplus goes to the ring. A detach returns the room to
 * the leases' share without taking slabs out of the ring. */
static void test_lease_share_follows(void)
{
    struct node *n;
    struct app *a;
    struct app *b;
    const struct vsr_io_pool *pool;
    uint32_t regions = core_limits.input_leases + EVENTS;
    uint32_t reserve;
    uint32_t room;

    world_open(1, 32);
    n = node_open(0);
    pool = &n->io->pool;
    reserve = vsr_io_engine_reserve(&n->io->options.limits);
    room = SLABS - reserve - 2 - (LINKS + STREAMS + 4);
    run_for(20 * MS);
    CHECK(pool->lease_share == room);
    CHECK(pool->kernel_count == LINKS + STREAMS + 4);
    CHECK(pool->free_count == SLABS - pool->kernel_count);
    a = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, a, 20000));
    run_for(20 * MS);
    CHECK(pool->lease_share == room);
    CHECK(pool->kernel_count == LINKS + STREAMS + 4);
    /* Every entry attached: the share is the sum, the rest is the ring's. */
    b = app_attach(n, 1, cluster_of(2), 1, 1, VSR_START_NEW);
    CHECK(pool->lease_share == 2 * regions);
    CHECK(run_until(app_normal, b, 20000));
    run_for(20 * MS);
    CHECK(pool->kernel_count == SLABS - reserve - 2 - 2 * regions);
    /* An entry is free again: the room, with the ring's slabs left in it. */
    stop_app(b);
    detach_app(b);
    CHECK(pool->lease_share == room);
    CHECK(pool->kernel_count == SLABS - reserve - 2 - 2 * regions);
    stop_app(a);
    detach_app(a);
    CHECK(pool->lease_share == room);
    close_node(n);
    world_close();
}

/* Two replicas of two clusters share one engine; one attaches while the
 * other has requests in flight, one stops and detaches while the other
 * keeps serving, and the stopped one comes back with RECOVER over its
 * log, the recovered row reaching the core through the store. */
static void test_busy_attach_detach(void)
{
    struct node *n;
    struct app *a;
    struct app *b;
    struct replies_at_least want_a;
    struct replies_at_least want_b;
    struct vsr_status core;
    uint64_t committed;

    world_open(1, 13);
    n = node_open(0);
    a = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, a, 20000));
    for (uint64_t c = 1; c <= 3; ++c) {
        submit_request(a, c, 1);
    }
    /* b attaches with a's requests queued. */
    b = app_attach(n, 1, cluster_of(2), 1, 1, VSR_START_NEW);
    want_a.app = a;
    want_a.replies = 3;
    CHECK(run_until(replies_reached, &want_a, 20000));
    CHECK(run_until(app_normal, b, 20000));
    for (uint64_t c = 1; c <= 3; ++c) {
        submit_request(b, c, 1);
        submit_request(a, c, 2);
    }
    /* a stops with b's requests in flight; b keeps going. */
    core_event(a, VSR_EVENT_STOP, 0, 0, NULL, 0);
    CHECK(run_until(app_stopped, a, 20000));
    vsr_io_replica_status(a->replica, &core, NULL);
    committed = core.committed;
    CHECK(committed >= 3);
    detach_app(a);
    want_b.app = b;
    want_b.replies = 3;
    CHECK(run_until(replies_reached, &want_b, 20000));
    CHECK(b->replies_ok == 3);
    submit_request(b, 1, 2);
    /* a again, RECOVER from its log while b serves. */
    a = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_RECOVER);
    CHECK(a->replica == &n->io->replicas[0]);
    CHECK(run_until(app_normal, a, 50000));
    vsr_io_replica_status(a->replica, &core, NULL);
    CHECK(core.committed >= committed);
    CHECK(a->replica->store.readable > 0);
    want_b.replies = 4;
    CHECK(run_until(replies_reached, &want_b, 20000));
    submit_request(a, 4, 1);
    want_a.app = a;
    want_a.replies = 1;
    CHECK(run_until(replies_reached, &want_a, 20000));
    CHECK(a->replies_ok == 1);
    stop_app(a);
    stop_app(b);
    detach_app(a);
    detach_app(b);
    close_node(n);
    world_close();
}

/* vsr_io_prepare fills the batch in 7.4's order: provision (not a
 * record), the links' records, the streams', then per replica the
 * store's and the snapshot module's; the deadline is the earliest engine
 * deadline, or now when the batch filled up. */
static void test_prepare(void)
{
    struct node *n;
    struct app *app;
    struct vsr_io_sqe sqes[BATCH];
    struct vsr_io_op ops[OPS];
    struct replies_at_least want;
    uint32_t count = 0;
    uint32_t flags = 0;
    uint32_t provides;
    uint64_t deadline = 0;
    uint64_t now;
    bool store_seen = false;

    world_open(1, 14);
    n = node_open(0);
    n->wrap.ordered = true;
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    now = n->ex.ops->now(n->ex.ctx);
    /* The first poll steps the core with TIME alone: its RECOVERY LOAD
     * opens the store; the core's deadline is armed. */
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0);
    CHECK(app->replica->store.state == VSR_IO_STORE_OPENING);
    /* A batch of exactly the listener chain: it fills, deadline now. */
    /* The provision is a PROVIDE record at the end of the batch
     * (decisions/pure-engine-primitives), which the executor runs before the
     * rest: no provide() call. */
    provides = n->wrap.provides;
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, VSR_IO_ENGINE_BATCH_MIN,
                                 &count, &deadline)) == VSR_OK);
    CHECK(n->wrap.provides == provides);
    CHECK(count == VSR_IO_ENGINE_BATCH_MIN && deadline == now);
    for (uint32_t i = 0; i + 1 < count; ++i) {
        CHECK(slot_kind(sqes[i].user_data) == VSR_IO_SLOT_LISTEN);
    }
    CHECK(sqes[0].opcode == VSR_IO_SQE_SOCKET);
    CHECK(sqes[3].opcode == VSR_IO_SQE_ACCEPT);
    CHECK(sqes[4].opcode == VSR_IO_SQE_PROVIDE && sqes[4].flags == 0);
    CHECK(sqes[4].buffer_group == GROUP);
    /* An entry is free: the ring gets its least share, not the room
     * (decisions/lease-slabs). */
    CHECK(sqes[4].length == LINKS + STREAMS + 4);
    CHECK(sqes[4].addr == n->io->provide_buffers);
    CHECK(sqes[4].user_data == vsr_io_engine_provide_user_data(n->io));
    CHECK(n->io->pool.kernel_count == sqes[4].length);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0, 0) ==
          0);
    /* Then the store's open, of its directory. */
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    CHECK(count >= 1 && count < BATCH);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t kind = slot_kind(sqes[i].user_data);

        if (kind == VSR_IO_SLOT_FILE) {
            store_seen = true;
        } else {
            /* Nothing more to provide: no PROVIDE record either. */
            CHECK(kind == VSR_IO_SLOT_LISTEN || kind == VSR_IO_SLOT_RECV);
            CHECK(!store_seen); /* Links first. */
        }
    }
    CHECK(store_seen);
    CHECK(deadline == vsr_io_deadlines_earliest(&n->io->deadlines));
    CHECK(deadline > now && deadline != VSR_NO_DEADLINE);
    CHECK(deadline <= app->replica->core_deadline);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0, 0) ==
          0);
    CHECK(run_until(app_normal, app, 20000));
    /* decisions/snapshot-fetch: an outcome the snapshot module decides arms the
     * replica's CAPTURE deadline at the engine's time; prepare's deadline
     * (computed after every module prepared) returns the loop at once, and
     * the next poll consumes it. Armed here by hand: no unit scenario
     * makes the module decide one in its prepare. */
    {
        uint64_t at = n->io->now;
        uint32_t k = 0;

        vsr_io_deadlines_arm(&n->io->deadlines, app->replica->deadline_capture,
                             at);
        CHECK(PURE(n, vsr_io_prepare(n->io, at, sqes, BATCH, &count,
                                     &deadline)) == VSR_OK);
        CHECK(deadline == at);
        CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0,
                                         0) >= 0);
        CHECK(PURE(n, vsr_io_poll(n->io, at, ops, OPS, &k, &flags)) == VSR_OK);
        CHECK(vsr_io_deadlines_earliest(&n->io->deadlines) > at);
    }
    /* The store first, then snapshots: requests beside a capture. */
    want.app = app;
    for (uint64_t i = 1; n->wrap.joined == 0; ++i) {
        CHECK(i < 20);
        core_event(app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        for (uint64_t c = 1; c <= 4; ++c) {
            submit_request(app, c, i);
        }
        want.replies = 4 * i;
        CHECK(run_until(replies_reached, &want, 20000));
    }
    run_for(50 * MS); /* The capture ends. */
    stop_app(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* A completion whose slot was freed since (a stale generation), a
 * completion repeated after its record's last one, a foreign tag: each
 * dropped by the slot table and counted, the owning module never called;
 * the engine goes on. Every store, link and snapshot slot kind was
 * dispatched on the way. */
static void test_stale_completions(void)
{
    struct node *n;
    struct app *app;
    struct replies_at_least want;
    uint32_t kinds[VSR_IO_SLOT_KINDS];
    uint32_t replayed = 0;
    uint64_t rejected;

    world_open(1, 15);
    n = node_open(0);
    n->wrap.logging = true;
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    for (uint64_t c = 1; c <= 3; ++c) {
        submit_request(app, c, 1);
    }
    want.app = app;
    want.replies = 3;
    CHECK(run_until(replies_reached, &want, 20000));
    core_event(app, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
    run_for(100 * MS);
    n->wrap.logging = false;
    memset(kinds, 0, sizeof(kinds));
    for (uint32_t i = 0; i < n->wrap.log_count; ++i) {
        uint8_t kind = slot_kind(n->wrap.log[i].user_data);

        if (VSR_IO_OWNER(n->wrap.log[i].user_data) == OWNER &&
            kind < VSR_IO_SLOT_KINDS) {
            kinds[kind]++;
        }
    }
    CHECK(kinds[VSR_IO_SLOT_WRITE] > 0 && kinds[VSR_IO_SLOT_FLUSH] > 0);
    CHECK(kinds[VSR_IO_SLOT_SUPER] > 0 && kinds[VSR_IO_SLOT_FILE] > 0);
    CHECK(kinds[VSR_IO_SLOT_CLIENTS] > 0);
    /* Replays of every logged completion whose slot is free or reused. */
    rejected = n->io->slots.rejected;
    for (uint32_t i = 0; i < n->wrap.log_count; ++i) {
        const struct vsr_io_cqe *cqe = &n->wrap.log[i];
        uint32_t index = (uint32_t)((cqe->user_data >> 24) & 0xFFFFFFu);
        uint32_t generation = (uint32_t)(cqe->user_data & 0xFFFFFFu);
        const struct vsr_io_slot *slot;

        if (VSR_IO_OWNER(cqe->user_data) != OWNER ||
            index >= n->io->slots.count) {
            continue;
        }
        slot = &n->io->slots.slots[index];
        if (slot->kind != VSR_IO_SLOT_FREE &&
            (slot->generation & 0xFFFFFFu) == generation) {
            continue; /* Live: a duplicate would be a new completion. */
        }
        CHECK(PURE(n, vsr_io_complete(n->io, cqe, 1)) == VSR_OK);
        replayed++;
    }
    CHECK(replayed > 10);
    CHECK(n->io->slots.rejected == rejected + replayed);
    /* The engine is unharmed. */
    submit_request(app, 1, 2);
    want.replies = 4;
    CHECK(run_until(replies_reached, &want, 20000));
    CHECK(app->replies_ok == 4);
    stop_app(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* EXTERNAL handshakes: the HANDSHAKE ops the link module emits at both
 * ends of a peer link are completed through rail COMPLETE events, which
 * the engine routes by id to the link module; two of a group of three
 * then commit over the links. (An inbound EXTERNAL link is a peer link:
 * without a HELLO its purpose is unknown, so a stream cannot be carried;
 * open/link-external-stream-purpose.) */
static void test_external(void)
{
    struct vsr_io_options options;
    struct group g;
    struct app *primary;
    struct replies_at_least want;

    world_open(2, 16);
    for (uint32_t i = 0; i < 2; ++i) {
        options = engine_options(&world.node[i]);
        options.handshake = VSR_IO_HANDSHAKE_EXTERNAL;
        node_open_with(i, &options);
        world.node[i].external_peer = 2 - i;
    }
    mesh(2, cluster_of(4));
    memset(&g, 0, sizeof(g));
    g.count = 2;
    for (uint32_t i = 0; i < 2; ++i) {
        g.apps[i] = app_attach(&world.node[i], 0, cluster_of(4), i + 1, 3,
                               VSR_START_NEW);
    }
    CHECK(run_until(group_normal, &g, 200000));
    CHECK(world.node[0].handshakes >= 1 && world.node[1].handshakes >= 1);
    primary = group_primary(&g);
    CHECK(primary != NULL);
    submit_request(primary, 1, 1);
    want.app = primary;
    want.replies = 1;
    CHECK(run_until(replies_reached, &want, 200000));
    CHECK(primary->replies_ok == 1);
    group_close(&g);
    world_close();
}

/* vsr_io_run over the simulation: the wrapper's submit_and_wait advances
 * the simulated clock until the node is ready, as a blocking wait would.
 * The hooks are the caller: it takes the ops, answers them, stops the
 * replica after three replies, detaches it, closes the engine; run
 * returns once closed. A refused submission is offered again; a
 * programming errno ends run (include/vsr-io.h). */
struct run_ctx {
    struct node *n;
    struct app *app;
    bool submitted;
    bool stopping;
    bool closing;
    uint32_t steps;
    uint32_t completes;
    /* The refused hook's calls, and the last one's event and status. */
    uint32_t refused;
    struct vsr_io_event refused_event;
    int refused_status;
};

/* Traces a call of vsr_io_run's, and keeps the batches of the first
 * refusal and of the offer after the last. */
static void trace_call(struct wrap *w, struct node *n,
                       const struct vsr_io_sqe *sqes, uint32_t count,
                       uint32_t want, uint64_t deadline_ns, int rc,
                       uint32_t taken)
{
    struct vsr_io_stats stats;
    struct wrap_call *call;

    if (!w->tracing) {
        return;
    }
    if (rc < 0 && count > 0) {
        if (w->refused_count == 0) {
            memcpy(w->refused, sqes, (size_t)count * sizeof(*sqes));
            w->refused_count = count;
        }
        w->offering = true;
    } else if (rc == 0 && count > 0 && w->offering) {
        memcpy(w->offered, sqes, (size_t)count * sizeof(*sqes));
        w->offered_count = count;
        w->offering = false;
    }
    if (w->calls_count == WRAP_CALLS) {
        return;
    }
    vsr_io_get_stats(n->io, &stats);
    call = &w->calls[w->calls_count++];
    call->count = count;
    call->want = want;
    call->now = wrap_now(w);
    call->deadline = deadline_ns;
    call->prepares = w->prepares;
    call->waiting = stats.waiting;
    call->rc = rc;
    call->taken = taken;
}

static int blocking_submit(void *ctx, const struct vsr_io_sqe *sqes,
                           uint32_t count, uint32_t *taken, uint32_t want,
                           uint64_t min_wait_ns, uint64_t deadline_ns)
{
    struct wrap *w = ctx;
    struct node *n = (struct node *)(void *)((unsigned char *)w -
                                             offsetof(struct node, wrap));
    uint32_t node = n->index;
    uint32_t took = 0;
    int rc =
        wrap_submit(ctx, sqes, count, &took, want, min_wait_ns, deadline_ns);

    trace_call(w, n, sqes, count, want, deadline_ns, rc, took);
    if (taken != NULL) {
        *taken = took;
    }
    if (rc != 0) {
        return rc;
    }
    for (uint32_t i = 0; i < 100000 && !vsr_sim_ready(world.sim, node); ++i) {
        if (vsr_sim_advance(world.sim) < 0) {
            /* Nothing can ever complete: a wait forever. */
            dump_node(&world.node[node]);
            CHECK(false);
        }
    }
    return 0;
}

static const struct vsr_io_executor_ops blocking_ops = {wrap_now,
                                                        wrap_random,
                                                        blocking_submit,
                                                        wrap_reap,
                                                        wrap_register_files,
                                                        wrap_update_file,
                                                        wrap_register_buffers,
                                                        wrap_update_buffer,
                                                        wrap_buffer_ring,
                                                        wrap_provide,
                                                        wrap_wake};

static uint32_t run_step(void *ctx, const struct vsr_io_op *ops, uint32_t count,
                         struct vsr_io_event *events, uint32_t capacity)
{
    struct run_ctx *run = ctx;
    struct node *n = run->n;
    uint32_t out;

    run->steps++;
    for (uint32_t i = 0; i < count; ++i) {
        app_op(n, &ops[i]);
    }
    if (run->app->attached && app_normal(run->app) && !run->submitted) {
        run->submitted = true;
        for (uint64_t c = 1; c <= 3; ++c) {
            submit_request(run->app, c, 1);
        }
    }
    if (run->app->attached && run->app->replies >= 3 && !run->stopping) {
        run->stopping = true;
        core_event(run->app, VSR_EVENT_STOP, 0, 0, NULL, 0);
    }
    if (run->app->attached &&
        run->app->replica->state == VSR_IO_REPLICA_STOPPED &&
        vsr_io_detach(run->app->replica) == VSR_OK) {
        run->app->attached = false;
        CHECK(vsr_deinit(vsr_io_replica_core(run->app->replica)) == VSR_OK);
    }
    if (!run->app->attached && !run->closing) {
        run->closing = true;
        CHECK(PURE(n, vsr_io_close(n->io)) == VSR_OK);
    }
    out = n->pending_count < capacity ? n->pending_count : capacity;
    memcpy(events, n->pending, (size_t)out * sizeof(*events));
    memmove(n->pending, n->pending + out,
            (size_t)(n->pending_count - out) * sizeof(n->pending[0]));
    n->pending_count -= out;
    return out;
}

static uint64_t run_prepare(void *ctx, struct vsr_io_sqe *sqes,
                            uint32_t capacity, uint32_t *count)
{
    struct run_ctx *run = ctx;

    (void)sqes;
    (void)capacity;
    run->n->wrap.prepares++;
    *count = 0;
    return VSR_NO_DEADLINE;
}

static void run_complete(void *ctx, const struct vsr_io_cqe *cqe)
{
    struct run_ctx *run = ctx;

    (void)cqe;
    run->completes++;
}

static void run_refused(void *ctx, const struct vsr_io_event *event, int status)
{
    struct run_ctx *run = ctx;

    run->refused++;
    run->refused_event = *event;
    run->refused_status = status;
}

/* One node, the blocking wrapper as its executor, one replica attached and
 * the hooks of a run_ctx. */
static struct node *run_open(struct run_ctx *run, struct vsr_io_hooks *hooks,
                             uint64_t seed)
{
    struct node *n;

    world_open(1, seed);
    n = node_open(0);
    /* vsr_io_run calls the executor itself (the loop may): the blocking
     * wrapper, without the purity guard, is the engine's here. */
    n->ex.ops = &blocking_ops;
    n->ex.ctx = &n->wrap;
    n->io->ex = n->ex;
    memset(run, 0, sizeof(*run));
    run->n = n;
    run->app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    memset(hooks, 0, sizeof(*hooks));
    hooks->ctx = run;
    hooks->complete = run_complete;
    hooks->step = run_step;
    hooks->prepare = run_prepare;
    hooks->refused = run_refused;
    return n;
}

/* Runs the node until the replica has answered its three requests and the
 * engine is closed, then deinits it; the world stays for the checks. */
static void run_close(struct run_ctx *run, struct vsr_io_hooks *hooks)
{
    struct node *n = run->n;
    struct vsr_io_stats stats;

    CHECK(vsr_io_run(n->io, hooks) == VSR_OK);
    CHECK(run->app->replies_ok == 3);
    CHECK(run->stopping && run->closing && !run->app->attached);
    CHECK(run->steps > 0 && n->wrap.prepares > 0 && run->completes == 0);
    CHECK(run->refused == 0);
    vsr_io_get_stats(n->io, &stats);
    CHECK(stats.failure == 0 && stats.waiting == 0);
    CHECK(node_closed(n));
    CHECK(vsr_io_deinit(n->io) == VSR_OK);
    n->open = false;
}

static void test_run(void)
{
    struct run_ctx run;
    struct vsr_io_hooks hooks;
    struct vsr_io_options options;
    struct vsr_io_stats stats;
    struct node *n;

    n = run_open(&run, &hooks, 17);
    run_close(&run, &hooks);
    CHECK(n->wrap.calls_count == 0);
    world_close();
    /* Without hooks: a programming errno ends the loop and stays the
     * engine's failure (on an engine with nothing in flight: after it the
     * engine cannot know which of its records the kernel took). A closed
     * engine returns it at once. */
    world_open(1, 17);
    options = engine_options(&world.node[0]);
    options.listen_count = 0;
    n = node_open_with(0, &options);
    n->ex.ops = &blocking_ops;
    n->ex.ctx = &n->wrap;
    n->io->ex = n->ex;
    wrap_fail(&n->wrap, -EINVAL, 1, 0);
    CHECK(vsr_io_run(n->io, NULL) == -EINVAL);
    vsr_io_get_stats(n->io, &stats);
    CHECK(stats.failure == -EINVAL && stats.waiting == 0);
    CHECK(n->wrap.calls_count == 1 && n->wrap.calls[0].rc == -EINVAL);
    CHECK(PURE(n, vsr_io_close(n->io)) == VSR_OK);
    CHECK(vsr_io_run(n->io, NULL) == -EINVAL);
    CHECK(n->wrap.calls_count == 1);
    CHECK(vsr_io_deinit(n->io) == VSR_OK);
    n->open = false;
    world_close();
}

/* The rule of include/vsr-io.h for a refused submission, over its first
 * batch (the engine's PROVIDE last): ENOMEM three times in a row, nothing
 * taken. Each refusal is followed by one call with no records, want 1 and
 * the engine's backoff for that many refusals; the next call with records
 * carries the same records in the same order, with neither prepare between
 * them; a shortage is never shown; the replica answers as test_run's. */
static void test_run_shortage(void)
{
    struct run_ctx run;
    struct vsr_io_hooks hooks;
    struct node *n = run_open(&run, &hooks, 41);
    const struct wrap *w = &n->wrap;
    uint64_t provide = vsr_io_engine_provide_user_data(n->io);
    bool provided = false;

    wrap_fail(&n->wrap, -ENOMEM, 3, 0);
    run_close(&run, &hooks);
    CHECK(w->calls_count >= 8);
    for (uint32_t i = 0; i < 3; ++i) {
        const struct wrap_call *refused = &w->calls[2 * i];
        const struct wrap_call *wait = &w->calls[2 * i + 1];

        CHECK(refused->count == w->refused_count);
        CHECK(refused->rc == -ENOMEM && refused->taken == 0);
        CHECK(wait->count == 0 && wait->want == 1 && wait->rc == 0);
        CHECK(wait->deadline ==
              refused->now + vsr_io_engine_backoff(n->io, i + 1));
        CHECK(refused->waiting == 0 && wait->waiting == 0);
        CHECK(refused->prepares == w->calls[0].prepares);
        CHECK(wait->prepares == w->calls[0].prepares);
    }
    CHECK(w->calls[6].rc == 0 && w->calls[6].prepares == w->calls[0].prepares);
    CHECK(w->calls[7].prepares > w->calls[0].prepares);
    for (uint32_t i = 0; i < w->refused_count; ++i) {
        provided = provided || w->refused[i].user_data == provide;
    }
    CHECK(provided);
    CHECK(w->offered_count == w->refused_count);
    CHECK(memcmp(w->offered, w->refused,
                 (size_t)w->refused_count * sizeof(w->refused[0])) == 0);
    world_close();
}

/* EAGAIN after a prefix that ends at a chain's end: the next call with
 * records carries exactly those after it, less the PROVIDE, which ran. */
static void test_run_prefix(void)
{
    struct run_ctx run;
    struct vsr_io_hooks hooks;
    struct node *n = run_open(&run, &hooks, 43);
    const struct wrap *w = &n->wrap;
    uint32_t taken;

    wrap_fail(&n->wrap, -EAGAIN, 1, 1);
    run_close(&run, &hooks);
    CHECK(w->calls_count >= 3);
    taken = w->calls[0].taken;
    CHECK(w->calls[0].rc == -EAGAIN && taken >= 1);
    CHECK((w->refused[taken - 1].flags & VSR_IO_SQE_LINK) == 0);
    CHECK(w->refused[w->refused_count - 1].opcode == VSR_IO_SQE_PROVIDE);
    CHECK(w->refused[w->refused_count - 1].user_data ==
          vsr_io_engine_provide_user_data(n->io));
    CHECK(taken + 1 < w->refused_count);
    CHECK(w->calls[1].count == 0 && w->calls[2].rc == 0);
    CHECK(w->offered_count == w->refused_count - taken - 1);
    CHECK(memcmp(w->offered, w->refused + taken,
                 (size_t)w->offered_count * sizeof(w->refused[0])) == 0);
    world_close();
}

/* An environment errno is shown while calls are refused, and cleared by
 * the call that takes every record. */
static void test_run_environment(void)
{
    struct run_ctx run;
    struct vsr_io_hooks hooks;
    struct node *n = run_open(&run, &hooks, 47);
    const struct wrap *w = &n->wrap;

    wrap_fail(&n->wrap, -EADDRINUSE, 2, 0);
    run_close(&run, &hooks);
    CHECK(w->calls_count >= 6);
    CHECK(w->calls[0].rc == -EADDRINUSE && w->calls[0].waiting == 0);
    for (uint32_t i = 1; i <= 4; ++i) {
        CHECK(w->calls[i].waiting == EADDRINUSE);
    }
    CHECK(w->calls[2].rc == -EADDRINUSE && w->calls[4].rc == 0);
    CHECK(w->calls[4].count == w->refused_count);
    CHECK(w->calls[5].waiting == 0);
    world_close();
}

/* The refused hook over a node with one stream: of two STREAM_OPENs in one
 * step, the second finds no free stream and reaches the hook with ELIMIT,
 * then is dropped and counted. A NULL hook drops and counts it alike. The
 * next step closes the engine while the first one's stream still dials: no
 * record or deadline of the stream's is left to wake the loop, which must
 * still end it and return. */
#define REFUSING_STEPS 1000u /* Far more than the run takes. */
struct refusing {
    struct node *n;
    struct vsr_io_stream_open open;
    uint32_t steps;
    bool closing;
    uint32_t refused;
    struct vsr_io_event event;
    int status;
};

static uint32_t refusing_step(void *ctx, const struct vsr_io_op *ops,
                              uint32_t count, struct vsr_io_event *events,
                              uint32_t capacity)
{
    struct refusing *r = ctx;

    for (uint32_t i = 0; i < count; ++i) {
        app_op(r->n, &ops[i]);
    }
    CHECK(r->steps < REFUSING_STEPS);
    if (++r->steps == 1) {
        CHECK(capacity >= 2);
        for (uint32_t i = 0; i < 2; ++i) {
            memset(&events[i], 0, sizeof(events[i]));
            events[i].kind = VSR_IO_EVENT_STREAM_OPEN;
            events[i].event.id = 11 + i;
            events[i].event.data = &r->open;
            events[i].event.lease = 1;
        }
        return 2;
    }
    if (!r->closing) {
        r->closing = true;
        CHECK(r->n->io->streams.active == 1 && r->n->stream_ends == 0);
        CHECK(r->n->io->streams.streams[0].state == VSR_IO_STREAM_DIALING);
        CHECK(PURE(r->n, vsr_io_close(r->n->io)) == VSR_OK);
    }
    return 0;
}

static void refusing_refused(void *ctx, const struct vsr_io_event *event,
                             int status)
{
    struct refusing *r = ctx;

    r->refused++;
    r->event = *event;
    r->status = status;
}

static void test_run_refused_hook(void)
{
    static const unsigned char request[] = "limit";

    for (uint32_t with_hook = 0; with_hook < 2; ++with_hook) {
        struct refusing r;
        struct vsr_io_hooks hooks;
        struct vsr_io_options options;
        struct vsr_io_address address;
        struct node *n;

        world_open(2, 53);
        options = engine_options(&world.node[0]);
        options.limits.streams = 1;
        n = node_open_with(0, &options);
        n->ex.ops = &blocking_ops;
        n->ex.ctx = &n->wrap;
        n->io->ex = n->ex;
        address = node_address(1);
        CHECK(PURE(n, vsr_io_node_set(n->io, 2, &address)) == VSR_OK);
        memset(&r, 0, sizeof(r));
        r.n = n;
        r.open.node = 2;
        r.open.request.data = request;
        r.open.request.size = sizeof(request);
        memset(&hooks, 0, sizeof(hooks));
        hooks.ctx = &r;
        hooks.step = refusing_step;
        hooks.refused = with_hook != 0 ? refusing_refused : NULL;
        CHECK(vsr_io_run(n->io, &hooks) == VSR_OK);
        CHECK(n->io->events_rejected == 1);
        if (with_hook != 0) {
            CHECK(r.refused == 1 && r.status == VSR_ELIMIT);
            CHECK(r.event.kind == VSR_IO_EVENT_STREAM_OPEN);
            CHECK(r.event.event.id == 12 && r.event.event.data == &r.open);
        } else {
            CHECK(r.refused == 0);
        }
        CHECK(n->stream_ends == 1);
        CHECK(n->stream_end_status == VSR_IO_CANCELLED);
        CHECK(n->stream_end_bytes == 0);
        CHECK(node_closed(n));
        CHECK(vsr_io_deinit(n->io) == VSR_OK);
        n->open = false;
        world_close();
    }
}

/* prepare's deadline for a caller with its own loop: the engine's own while a
 * stream dials, the engine's time once a close made after the poll left the
 * stream nothing to wait for but the next poll, and the engine's own again (here
 * none) once that poll ended it. */
static void test_close_deadline(void)
{
    static const unsigned char request[] = "close";
    struct vsr_io_options options;
    struct vsr_io_address address;
    struct vsr_io_stream_open open;
    struct vsr_io_event event;
    struct vsr_io_sqe sqes[BATCH];
    struct vsr_io_op ops[OPS];
    struct node *n;
    uint32_t count = 0;
    uint32_t flags = 0;
    uint64_t deadline = 0;
    uint64_t own;
    uint64_t now;

    world_open(2, 59);
    options = engine_options(&world.node[0]);
    options.listen_count = 0;
    n = node_open_with(0, &options);
    address = node_address(1);
    CHECK(PURE(n, vsr_io_node_set(n->io, 2, &address)) == VSR_OK);
    now = n->ex.ops->now(n->ex.ctx);
    /* No stream: no deadline, nothing to come back for. */
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0 && flags == 0);
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    CHECK(count < BATCH && deadline == VSR_NO_DEADLINE);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0, 0) ==
          0);
    /* A stream that dials: its inactivity timer. */
    memset(&open, 0, sizeof(open));
    open.node = 2;
    open.request.data = request;
    open.request.size = sizeof(request);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.id = 21;
    event.event.data = &open;
    event.event.lease = 1;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &count)) == VSR_OK);
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0 && flags == 0);
    own = now + options.handshake_timeout_ns;
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    CHECK(count > 0 && count < BATCH && deadline == own);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0, 0) ==
          0);
    /* Its node runs no engine: it ends, and its records with it. */
    CHECK(run_until(stream_ended, n, 100000));
    run_for(MS);
    CHECK(n->stream_ends == 1 && n->io->streams.active == 0);
    CHECK(n->io->slots.free_count == n->io->slots.count);
    /* The next one is closed after the poll, before any record of its dial. */
    now = n->ex.ops->now(n->ex.ctx);
    event.event.id = 22;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &count)) == VSR_OK);
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0 && flags == 0);
    CHECK(PURE(n, vsr_io_close(n->io)) == VSR_OK);
    CHECK(n->io->streams.active == 1);
    CHECK(vsr_io_deadlines_earliest(&n->io->deadlines) == VSR_NO_DEADLINE);
    now += MS;
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    CHECK(count == 0 && deadline == now);
    CHECK(!node_closed(n));
    /* The poll it asks for ends the stream, once, and closes the engine. */
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 1 && ops[0].kind == VSR_IO_OP_STREAM_END);
    app_op(n, &ops[0]);
    CHECK(n->stream_ends == 2 && n->stream_end_status == VSR_IO_CANCELLED);
    CHECK(node_closed(n));
    CHECK(PURE(n, vsr_io_poll(n->io, now, ops, OPS, &count, &flags)) == VSR_OK);
    CHECK(count == 0 && flags == 0);
    CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count, &deadline)) ==
          VSR_OK);
    CHECK(count == 0 && deadline == VSR_NO_DEADLINE);
    CHECK(vsr_io_deinit(n->io) == VSR_OK);
    n->open = false;
    world_close();
}

/* -------------------------------------------------------------------------
 * Tests: bounds, timers and the close
 * ---------------------------------------------------------------------- */

/* A forwarded ring of two entries: an update's capacity is bounded by the
 * room left in it, so every op of every update is routed at once; the
 * poll reports OUTPUT_FULL and MORE while ops wait, and nothing is lost. */
static void test_small_ring(void)
{
    struct vsr_io_options options;
    struct node *n;
    struct app *app;
    struct replies_at_least want;

    world_open(1, 18);
    options = engine_options(&world.node[0]);
    options.limits.ops = 2;
    n = node_open_with(0, &options);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    for (uint64_t c = 1; c <= 4; ++c) {
        submit_request(app, c, 1);
    }
    want.app = app;
    want.replies = 4;
    CHECK(run_until(replies_reached, &want, 20000));
    CHECK(app->replies_ok == 4 && app->applied_entries >= 4);
    stop_app(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* Stream timers and the close: a SERVE the caller never answers ends both
 * sides RETRY at the inactivity timer (the STREAM deadline dispatched by
 * the poll); a requester's DATA op the caller holds keeps the stream, and
 * so the closing engine, alive until it is completed (the engine is not
 * closed while a stream is active). Neither it nor a source that lingers
 * makes prepare's deadline now, which would spin the loop. */
static void test_stream_timers(void)
{
    struct node *a;
    struct node *b;
    struct vsr_io_address address;
    struct vsr_io_event event;
    struct vsr_io_stream_open open;
    struct vsr_io_stream_write write;
    struct vsr_span span;
    struct vsr_io_sqe sqes[BATCH];
    uint32_t count = 0;
    uint64_t deadline = 0;
    static const unsigned char request[] = "timer";

    world_open(2, 19);
    a = node_open(0);
    b = node_open(1);
    address = node_address(1);
    CHECK(PURE(a, vsr_io_node_set(a->io, 2, &address)) == VSR_OK);
    address = node_address(0);
    CHECK(PURE(b, vsr_io_node_set(b->io, 1, &address)) == VSR_OK);
    memset(&open, 0, sizeof(open));
    open.node = 2;
    open.request.data = request;
    open.request.size = sizeof(request);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.id = 11;
    event.event.data = &open;
    event.event.lease = 1;
    b->hold_serve = true;
    queue_event(a, &event);
    CHECK(run_until(stream_served, b, 100000));
    CHECK(run_until(stream_ended, a, 100000));
    CHECK(a->stream_end_status == VSR_IO_RETRY && a->stream_end_bytes == 0);
    /* The source ended too, but its SERVE is the caller's until it
     * completes it: the refusal then frees the stream, with no END op
     * for a stream the caller never accepted (decisions/stream-early-ends). */
    run_for(300 * MS);
    CHECK(a->io->streams.active == 0 && b->io->streams.active == 1);
    CHECK(b->held_serve != 0);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_COMPLETE;
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = b->held_serve;
    event.event.status = VSR_IO_RETRY;
    queue_event(b, &event);
    run_for(10 * MS);
    CHECK(b->io->streams.active == 0 && b->stream_ends == 0);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.data = &open;
    event.event.lease = 1;
    /* A stream whose DATA the requester's caller holds, then the close. */
    b->hold_serve = false;
    b->stream_serves = 0;
    a->stream_ends = 0;
    a->hold_data = true;
    event.event.id = 12;
    queue_event(a, &event);
    CHECK(run_until(stream_served, b, 100000));
    span.data = request;
    span.size = sizeof(request);
    memset(&write, 0, sizeof(write));
    write.stream = b->served_handle;
    write.write = 1;
    write.kind = VSR_IO_WRITE_BUFFERS;
    write.buffers.spans = &span;
    write.buffers.size = span.size;
    write.buffers.count = 1;
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_WRITE;
    event.event.data = &write;
    event.event.lease = 2;
    queue_event(b, &event);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_CLOSE;
    event.event.id = b->served_handle;
    queue_event(b, &event);
    /* The source alone runs: its END op is out, and it lingers on its link
     * until the requester, which has not read the END, closes it. Only its
     * inactivity timer is due: the loop may block. */
    for (uint32_t i = 0; i < 1000 && b->stream_ends == 0; ++i) {
        iterate(b);
        (void)vsr_sim_advance(world.sim);
    }
    CHECK(b->stream_ends == 1 && b->io->streams.active == 1);
    CHECK(PURE(b, vsr_io_prepare(b->io, b->io->now, sqes, BATCH, &count,
                                 &deadline)) == VSR_OK);
    CHECK(count == 0 && deadline > b->io->now && deadline != VSR_NO_DEADLINE);
    for (uint32_t i = 0; i < 100000 && a->held_data_count == 0; ++i) {
        CHECK(run_round());
    }
    CHECK(a->held_data_count == 1);
    close_io(a);
    run_for(500 * MS);
    CHECK(!node_closed(a));
    CHECK(a->io->streams.active == 1);
    /* It waits for its caller, not for a poll: the loop may block. */
    CHECK(PURE(a, vsr_io_prepare(a->io, a->io->now, sqes, BATCH, &count,
                                 &deadline)) == VSR_OK);
    CHECK(count == 0 && deadline == VSR_NO_DEADLINE);
    /* The caller completes its DATA op: the stream ends, the engine
     * closes. */
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_COMPLETE;
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = a->held_data[0];
    event.event.status = VSR_IO_OK;
    a->hold_data = false;
    a->held_data_count = 0;
    queue_event(a, &event);
    CHECK(run_until(node_closed, a, 100000));
    CHECK(a->stream_ends == 1);
    CHECK(vsr_io_deinit(a->io) == VSR_OK);
    a->open = false;
    close_node(b);
    world_close();
}

/* A peer that is not listening yet: the dial is refused, the node backs
 * off, and the DIAL deadline the poll dispatches redials it once it
 * listens; the group then commits. The peer itself never dials (it has
 * the primary's node caller-dialed and only emits LINK_WANTED), so the
 * redial is the only way the link comes up. */
static void test_redial(void)
{
    struct group g;
    struct app *primary;
    struct replies_at_least want;
    struct vsr_io_node_status status;

    world_open(2, 20);
    node_open(0);
    node_open(1);
    world.node[1].open = false; /* Its loop does not run yet. */
    mesh(2, cluster_of(5));
    CHECK(PURE((&world.node[1]), vsr_io_node_set(world.node[1].io, 1, NULL)) ==
          VSR_OK);
    memset(&g, 0, sizeof(g));
    g.count = 2;
    g.apps[0] =
        app_attach(&world.node[0], 0, cluster_of(5), 1, 3, VSR_START_NEW);
    run_for(20 * MS);
    CHECK(PURE((&world.node[0]),
               vsr_io_node_status(world.node[0].io, 2, &status)) == VSR_OK);
    CHECK(status.state != VSR_IO_NODE_LINKED);
    CHECK(status.last_error == -ECONNREFUSED);
    world.node[1].open = true;
    g.apps[1] =
        app_attach(&world.node[1], 0, cluster_of(5), 2, 3, VSR_START_NEW);
    CHECK(run_until(group_normal, &g, 200000));
    primary = group_primary(&g);
    CHECK(primary == g.apps[0]);
    submit_request(primary, 1, 1);
    want.app = primary;
    want.replies = 1;
    CHECK(run_until(replies_reached, &want, 200000));
    CHECK(primary->replies_ok == 1);
    CHECK(PURE((&world.node[0]),
               vsr_io_node_status(world.node[0].io, 2, &status)) == VSR_OK);
    CHECK(status.state == VSR_IO_NODE_LINKED);
    CHECK(world.node[1].links_wanted >= 1);
    group_close(&g);
    world_close();
}

struct new_view {
    const struct group *g;
    uint32_t except;
    uint64_t view;
};

static bool view_changed(void *ctx)
{
    const struct new_view *want = ctx;

    for (uint32_t i = 0; i < want->g->count; ++i) {
        const struct app *app = want->g->apps[i];

        if (i == want->except) {
            continue;
        }
        if (app->status.state != VSR_STATE_NORMAL ||
            app->status.view <= want->view ||
            app->status.primary == want->except + 1) {
            return false;
        }
    }
    return true;
}

/* TIME reaches the cores at every poll: once the primary is cut off, the
 * others' view timers expire, they change view and the new primary
 * commits; the old one rejoins when the partition heals. */
static void test_view_change(void)
{
    struct group g;
    struct app *primary;
    struct new_view want;
    struct replies_at_least replies;
    uint32_t old;

    world_open(3, 21);
    g = group_open(3, cluster_of(6));
    primary = group_primary(&g);
    CHECK(primary != NULL);
    old = primary->node->index;
    want.g = &g;
    want.except = old;
    want.view = primary->status.view;
    vsr_sim_isolate(world.sim, old, 1);
    CHECK(run_until(view_changed, &want, 400000));
    primary = NULL;
    for (uint32_t i = 0; i < g.count; ++i) {
        if (i != old && g.apps[i]->status.primary == i + 1) {
            primary = g.apps[i];
        }
    }
    CHECK(primary != NULL);
    submit_request(primary, 1, 1);
    replies.app = primary;
    replies.replies = primary->replies + 1;
    CHECK(run_until(replies_reached, &replies, 400000));
    CHECK(primary->last_reply_status == VSR_REPLY_OK);
    vsr_sim_isolate(world.sim, old, 0);
    CHECK(run_until(group_normal, &g, 400000));
    group_close(&g);
    world_close();
}

/* -------------------------------------------------------------------------
 * Test: the primitives never call the executor
 * (decisions/pure-engine-primitives)
 * ---------------------------------------------------------------------- */

/* In replicated mode the core never SYNCs: the store flushes its writes
 * every flush_interval_ns (100 ms at zero) on the replica's FLUSH
 * deadline. Nothing else asks for that flush, so prepare's deadline must
 * cover it and the next poll must let the store issue it; the log then
 * becomes durable with no further event. A STOP and detach end it, the
 * store closing with nothing of the core's queued (STOPPED means every op
 * completed). */
static void test_replicated_flush(void)
{
    struct node *n;
    struct app *app;
    struct replies_at_least want;
    struct vsr_io_store_status store;
    struct vsr_io_sqe sqes[BATCH];
    uint64_t deadline = 0;
    uint64_t flush_at;
    uint32_t count = 0;

    world_open(1, 23);
    world.durability = VSR_REPLICATED;
    n = node_open(0);
    app = app_attach(n, 0, cluster_of(1), 1, 1, VSR_START_NEW);
    CHECK(run_until(app_normal, app, 20000));
    for (uint64_t i = 1; i <= 3; ++i) {
        (void)submit_request(app, i, 1);
    }
    want.app = app;
    want.replies = 3;
    CHECK(run_until(replies_reached, &want, 20000));
    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.durable == 0);
    /* Written but not flushed: the FLUSH deadline is armed within the
     * interval and prepare reports it (or something earlier). */
    CHECK(run_until(store_written, app, 20000));
    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.durable < store.readable);
    flush_at = n->io->deadlines.entries[app->replica->deadline_flush].when;
    CHECK(flush_at != VSR_NO_DEADLINE);
    CHECK(flush_at <= n->io->now + 100 * MS);
    CHECK(PURE(n, vsr_io_prepare(n->io, n->io->now, sqes, BATCH, &count,
                                 &deadline)) == VSR_OK);
    CHECK(deadline <= flush_at);
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, NULL, 0, 0, 0) ==
          0);
    run_for(150 * MS);
    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.durable == store.readable);
    CHECK(store.error == 0);
    stop_app(app);
    detach_app(app);
    close_node(n);
    world_close();
}

/* Every test runs with the purity guard armed around the primitives (and
 * the routing seam, the modules' polls, close and the node calls); this one
 * checks the guard itself, then runs a scenario across links, TRUSTED
 * handshakes and takeovers, a stream with a FILE write, the store, a
 * capture, a detach (whose slot clears are records) and a RECOVER, and
 * reads the counters: the executor was called only outside them. */
static void test_purity(void)
{
    struct pure_executor guard;
    struct vsr_io_executor inner;
    struct vsr_io_executor guarded;
    struct group g;
    struct app *primary;
    struct replies_at_least want;
    struct vsr_status core;
    uint64_t calls[NODES];

    memset(&core, 0, sizeof(core));
    /* The guard: a call while armed is a violation, one while not is not. */
    world_open(1, 22);
    inner = vsr_sim_executor(world.sim, 0);
    guarded = pure_executor_init(&guard, inner, false);
    (void)guarded.ops->now(guarded.ctx);
    CHECK(guard.calls == 1 && guard.violations == 0);
    pure_executor_arm(&guard);
    pure_executor_arm(&guard);
    (void)guarded.ops->now(guarded.ctx);
    pure_executor_disarm(&guard);
    guarded.ops->wake(guarded.ctx);
    pure_executor_disarm(&guard);
    CHECK(guard.calls == 3 && guard.violations == 2);
    CHECK(strcmp(guard.last, "wake") == 0);
    world_close();
    /* A group of three, requests, a capture at the primary. */
    world_open(3, 23);
    g = group_open(3, cluster_of(7));
    for (uint32_t i = 0; i < 3; ++i) {
        calls[i] = world.node[i].pure.calls;
        CHECK(calls[i] > 0); /* init and attach registered. */
        CHECK(world.node[i].pure.violations == 0);
    }
    primary = group_primary(&g);
    CHECK(primary != NULL);
    for (uint64_t c = 1; c <= 3; ++c) {
        submit_request(primary, c, 1);
    }
    want.app = primary;
    want.replies = 3;
    CHECK(run_until(replies_reached, &want, 200000));
    /* Successive checkpoints: each capture and publication releases the
     * kept slot of the file before it, a slot clear made at run time. */
    for (uint64_t round = 2; round <= 4; ++round) {
        uint64_t checkpoint = core.checkpoint_op;

        core_event(primary, VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
        run_for(200 * MS);
        vsr_io_replica_status(primary->replica, &core, NULL);
        CHECK(core.checkpoint_op > checkpoint);
        for (uint64_t c = 1; c <= 3; ++c) {
            submit_request(primary, c, round);
        }
        want.replies += 3;
        CHECK(run_until(replies_reached, &want, 200000));
    }
    CHECK(primary->captures >= 3);
    CHECK(primary->node->io->file_slots_free_count > 0);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(world.node[i].pure.violations == 0);
        CHECK(world.node[i].pure.calls > calls[i]); /* The loop's own. */
    }
    group_close(&g);
    world_close();
}

int main(int argc, char **argv)
{
    const char *only = getenv("VSR_ENGINE_TEST");

    (void)argc;
    (void)argv;
#define RUN(test)                                                              \
    do {                                                                       \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            test();                                                            \
            printf("%s: ok\n", #test);                                         \
        }                                                                      \
    } while (0)
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(test_single_replica);
    RUN(test_route_order);
    RUN(test_route_kinds);
    RUN(test_route_capture);
    RUN(test_attach_errors);
    RUN(test_entry_errors);
    RUN(test_submit_errors);
    RUN(test_refused_events);
    RUN(test_refused_requests);
    RUN(test_room_first);
    RUN(test_queued_refusal);
    RUN(test_status_and_flags);
    RUN(test_status_waiting);
    RUN(test_stop_waiting);
    RUN(test_running_store_waits);
    RUN(test_stop_running_store_waits);
    RUN(test_image_order);
    RUN(test_image_damaged);
    RUN(test_image_failed);
    RUN(test_image_none);
    RUN(test_image_left_out);
    RUN(test_image_once);
    RUN(test_image_completion);
    RUN(test_image_stop);
    RUN(test_queued_messages);
    RUN(test_group);
    RUN(test_capture);
    RUN(test_store_slots_set_aside);
    RUN(test_stream);
    RUN(test_busy_attach_detach);
    RUN(test_attach_slabs);
    RUN(test_lease_share_follows);
    RUN(test_prepare);
    RUN(test_stale_completions);
    RUN(test_external);
    RUN(test_run);
    RUN(test_run_shortage);
    RUN(test_run_prefix);
    RUN(test_run_environment);
    RUN(test_run_refused_hook);
    RUN(test_close_deadline);
    RUN(test_close_listener);
    RUN(test_small_ring);
    RUN(test_stream_timers);
    RUN(test_redial);
    RUN(test_view_change);
    RUN(test_replicated_flush);
    RUN(test_purity);
#undef RUN
    return 0;
}
