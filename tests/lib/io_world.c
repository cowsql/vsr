#define _GNU_SOURCE
#include "config.h"

#include "lib/io_world.h"

#include "internal.h"
#include "io/codec.h"
#include "io/engine.h"
#include "io/errors.h"
#include "lib/check.h"
#include "lib/history.h"
#include "lib/memory_cluster.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <poll.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/*
 * The engine world of tests/lib/io_world.h. Memory: every engine, payload
 * pool, replica and tail lives in banks, two per node, mapped on first use
 * and kept for the process, so an abandoned engine's memory (a crash) is
 * never reused by its successor while a ring may still be tearing down,
 * and never freed at all.
 */

#define ENGINE_BYTES (2u << 20)
#define PAYLOAD_BYTES (8u << 20) /* The default 128 slabs of 64 KiB. */
#define REPLICA_BYTES (6u << 20)
#define TAIL_BYTES (1u << 20)
#define BANKS 2u
#define BATCH IOW_BATCH
#define OPS_MAX 64u
#define CQES 256u
#define PORT 7000u

struct iow_world iow;

/* Memory banks, mapped anonymously on first use and kept for the process:
 * io_uring pins only anonymous memory for its registered buffers (a large
 * static array can begin inside .data's last, file-backed page), and a
 * crashed ring's teardown may still hold its pages for a while. */
enum bank_kind {
    BANK_ENGINE,
    BANK_PAYLOAD,
    BANK_REPLICA,
    BANK_TAIL,
    BANKS_KINDS
};

static const size_t bank_bytes[BANKS_KINDS] = {ENGINE_BYTES, PAYLOAD_BYTES,
                                               REPLICA_BYTES, TAIL_BYTES};
static unsigned char *banks[BANKS_KINDS][IOW_NODES][BANKS][IOW_REPLICAS];

static unsigned char *bank(uint32_t kind, uint32_t node, uint32_t index,
                           uint32_t replica)
{
    unsigned char **slot = &banks[kind][node][index][replica];

    if (*slot == NULL) {
        void *p = mmap(NULL, bank_bytes[kind], PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

        CHECK(p != MAP_FAILED);
        *slot = p;
    }
    return *slot;
}
static unsigned char stream_memory[IOW_NODES][IOW_STREAMS][IOW_STREAM_BYTES];
static unsigned char file_bytes[IOW_FILE_BYTES];
static bool file_bytes_ready;
/* The bytes of every command past its number: a window of this read-only
 * pattern at an offset below IOW_COMMAND_MAX drawn from the command's client
 * and number, so a lease holds only the number. */
#define COMMAND_PATTERN_SEED UINT64_C(0xC0AA)
static unsigned char command_pattern[2 * IOW_COMMAND_MAX];
/* The bytes of each lease too large for struct iow_lease: the results of an
 * APPLY's entries, IOW_RESULT_MAX apart, or the body iow_submit_request
 * copied. They live as long as the lease. */
#define LEASE_BYTES (16u * IOW_RESULT_MAX)
_Static_assert(IOW_BODY_MAX <= LEASE_BYTES, "a lease's bytes hold a body");
static unsigned char lease_memory[IOW_NODES][IOW_REPLICAS][IOW_LEASES]
                                 [LEASE_BYTES];
static struct faulty_executor faulty_memory[IOW_NODES];
static uint64_t cookie_counter = 1;
static uint64_t lease_counter = 1;
static uint64_t client_numbers[64];

/* The I/O engine handles STORE itself. Observe its packed RESTORE boundary
 * before consuming forwarded ops, and keep it even if a later hint changes
 * the store's view before that history finishes installing. */
struct iow_history_watch {
    uint64_t restored;
    uint32_t staged_restart;
    uint32_t held_restart;
};

static struct iow_history_watch history_watches[IOW_NODES][IOW_REPLICAS];

static struct iow_history_watch *history_watch(const struct iow_app *app)
{
    return &history_watches[app->node->index][app->index];
}

static void app_op(struct iow_node *n, const struct vsr_io_op *op);

/* -------------------------------------------------------------------------
 * Helpers
 * ---------------------------------------------------------------------- */

static uint64_t mix(uint64_t x)
{
    x += UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ (x >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94D049BB133111EB);
    return x ^ (x >> 31);
}

uint8_t iow_pattern_byte(uint64_t seed, uint64_t offset)
{
    return (uint8_t)(mix(seed ^ mix(offset >> 3)) >> ((offset & 7u) * 8u));
}

#define FNV_BASIS UINT64_C(0xCBF29CE484222325)

static uint64_t fnv(uint64_t h, const void *bytes, size_t size)
{
    const unsigned char *p = bytes;

    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= UINT64_C(0x100000001B3);
    }
    return h;
}

static void put64(unsigned char *p, uint64_t v)
{
    for (uint32_t i = 0; i < 8; ++i) {
        p[i] = (unsigned char)(v >> (8 * i));
    }
}

static uint64_t get64(const unsigned char *p)
{
    uint64_t v = 0;

    for (uint32_t i = 0; i < 8; ++i) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static uint64_t monotonic(void)
{
    struct timespec ts;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

uint64_t iow_now(void)
{
    return iow.backend == IOW_SIM ? vsr_sim_now(iow.sim) : monotonic();
}

struct vsr_id iow_cluster(uint64_t n)
{
    struct vsr_id id = {0xC1u, n};

    return id;
}

struct vsr_id iow_client(uint64_t n)
{
    struct vsr_id id = {0xC11E47u, n};

    return id;
}

static bool id_equal(struct vsr_id a, struct vsr_id b)
{
    return a.hi == b.hi && a.lo == b.lo;
}

uint8_t iow_slot_kind(uint64_t user_data)
{
    return (uint8_t)(user_data >> 48);
}

bool iow_match_opcode(void *opcode, const struct vsr_io_sqe *sqe)
{
    return VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
           sqe->opcode == (uint8_t)(uintptr_t)opcode;
}

#define NAMED(e) {e, #e}

const struct iow_errno iow_shortage[IOW_SHORTAGES] = {
    NAMED(ENOMEM), NAMED(ENOBUFS), NAMED(EAGAIN), NAMED(EBUSY),
    NAMED(EINTR),  NAMED(EMFILE),  NAMED(ENFILE),
};

const struct iow_errno iow_environment[IOW_ENVIRONMENTS] = {
    NAMED(EADDRINUSE),   NAMED(EADDRNOTAVAIL), NAMED(EACCES),
    NAMED(EPERM),        NAMED(EROFS),         NAMED(ENOSPC),
    NAMED(EDQUOT),       NAMED(EIO),           NAMED(ENODEV),
    NAMED(ENOENT),       NAMED(ENETDOWN),      NAMED(ENETUNREACH),
    NAMED(ENONET),       NAMED(EHOSTDOWN),     NAMED(EHOSTUNREACH),
    NAMED(ECONNREFUSED), NAMED(ECONNRESET),    NAMED(ECONNABORTED),
    NAMED(ETIMEDOUT),    NAMED(EPIPE),         NAMED(ESHUTDOWN),
};

#undef NAMED

bool iow_is_shortage(int value)
{
    for (uint32_t i = 0; i < IOW_SHORTAGES; ++i) {
        if (value == iow_shortage[i].value) {
            return true;
        }
    }
    return false;
}

static bool kinds_runs_first(const struct iow_kinds *k,
                             const struct vsr_io_sqe *sqe)
{
    return iow_slot_kind(sqe->user_data) == VSR_IO_SLOT_SHUTDOWN ||
           (sqe->opcode == VSR_IO_SQE_ACCEPT && k->error == ECONNABORTED);
}

static bool kinds_match(struct iow_kinds *k, const struct vsr_io_sqe *sqe)
{
    uint8_t kind = iow_slot_kind(sqe->user_data);

    if (VSR_IO_OWNER(sqe->user_data) != IOW_OWNER ||
        (sqe->flags & VSR_IO_SQE_SKIP_SUCCESS) != 0 ||
        kind >= VSR_IO_SLOT_KINDS || (k->kinds & IOW_KIND(kind)) == 0 ||
        (sqe->opcode == VSR_IO_SQE_RECV && k->error == ENOBUFS)) {
        return false;
    }
    k->hits[kind]++;
    k->accepts += sqe->opcode == VSR_IO_SQE_ACCEPT ? 1u : 0u;
    return true;
}

static bool kinds_in_kernel(void *ctx, const struct vsr_io_sqe *sqe)
{
    return !kinds_runs_first(ctx, sqe) && kinds_match(ctx, sqe);
}

static bool kinds_once_ran(void *ctx, const struct vsr_io_sqe *sqe)
{
    return kinds_runs_first(ctx, sqe) && kinds_match(ctx, sqe);
}

void iow_fail_kinds(struct iow_node *n, struct iow_kinds *k, uint32_t kinds,
                    int error, uint32_t count)
{
    CHECK(error > 0);
    k->kinds = kinds;
    k->error = error;
    iow_rule(n, kinds_in_kernel, k, IOW_FAIL_CHAINED, -error, count);
    iow_rule(n, kinds_once_ran, k, IOW_FAIL, -error, count);
}

/* A call into the engine with the purity guard armed
 * (decisions/pure-engine-primitives). */
#define PURE(node, call)                                                       \
    (pure_executor_arm(&(node)->pure), pure_end((node), (call)))

static int pure_end(struct iow_node *n, int result)
{
    pure_executor_disarm(&n->pure);
    return result;
}

/* -------------------------------------------------------------------------
 * The hook: targeted faults
 * ---------------------------------------------------------------------- */

static struct iow_mark *mark_find(struct iow_hook *h, uint64_t user_data)
{
    for (uint32_t i = 0; i < h->marks_count; ++i) {
        if (h->marks[i].user_data == user_data) {
            return &h->marks[i];
        }
    }
    return NULL;
}

static void mark_drop(struct iow_hook *h, struct iow_mark *mark)
{
    uint32_t at = (uint32_t)(mark - h->marks);

    memmove(&h->marks[at], &h->marks[at + 1],
            (size_t)(h->marks_count - at - 1) * sizeof(h->marks[0]));
    h->marks_count--;
}

static uint64_t hook_now(void *ctx)
{
    struct iow_hook *h = ctx;

    return h->inner.ops->now(h->inner.ctx);
}

static void hook_random(void *ctx, void *bytes, size_t size)
{
    struct iow_hook *h = ctx;

    h->inner.ops->random(h->inner.ctx, bytes, size);
}

/* IOW_FAIL_CHAINED: the record is rewritten so that the kernel refuses it
 * before it does anything (no buffer selected, no byte moved, no descriptor
 * made), and cancels the rest of its LINK chain. */
static void fail_in_kernel(struct vsr_io_sqe *sqe)
{
    switch (sqe->opcode) {
    case VSR_IO_SQE_FILES_UPDATE:
        sqe->offset = UINT64_C(0xFFFFFF); /* Beyond any table: -EINVAL. */
        break;
    case VSR_IO_SQE_SOCKET:
        sqe->length = 0xFFFFu; /* No such family: -EAFNOSUPPORT. */
        break;
    case VSR_IO_SQE_CANCEL:
        CHECK((sqe->op_flags & VSR_IO_CANCEL_BY_FD) == 0);
        sqe->offset = 0; /* No record has user_data 0: -ENOENT. */
        break;
    default:
        sqe->fd = -1; /* No descriptor, fixed or not: -EBADF. */
        break;
    }
}

/* The batch reaches the inner executor whole and in place (a rewritten
 * record keeps its position), so its *taken is the caller's. */
static int hook_pass(struct iow_hook *h, const struct vsr_io_sqe *sqes,
                     uint32_t count, uint32_t *taken, uint32_t want,
                     uint64_t min_wait_ns, uint64_t deadline_ns)
{
    const struct vsr_io_sqe *out = sqes;

    for (uint32_t i = 0; i < count; ++i) {
        if (sqes[i].opcode == VSR_IO_SQE_PROVIDE) {
            h->provides++;
        }
        for (uint32_t r = 0; r < IOW_RULES; ++r) {
            struct iow_rule *rule = &h->rules[r];

            if (rule->count == 0 || !rule->match(rule->ctx, &sqes[i])) {
                continue;
            }
            rule->count--;
            rule->hits++;
            CHECK(h->marks_count < IOW_MARKS);
            h->marks[h->marks_count].user_data = sqes[i].user_data;
            h->marks[h->marks_count].action = rule->action;
            h->marks[h->marks_count].result = rule->result;
            h->marks_count++;
            if (rule->action == IOW_FAIL_CHAINED) {
                CHECK(count <= sizeof(h->batch) / sizeof(h->batch[0]));
                if (out == sqes) {
                    memcpy(h->batch, sqes, (size_t)count * sizeof(*sqes));
                    out = h->batch;
                }
                fail_in_kernel(&h->batch[i]);
            }
            break;
        }
    }
    return h->inner.ops->submit_and_wait(h->inner.ctx, out, count, taken, want,
                                         min_wait_ns, deadline_ns);
}

static bool engine_batch(const struct vsr_io_sqe *sqes, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (VSR_IO_OWNER(sqes[i].user_data) == IOW_OWNER) {
            return true;
        }
    }
    return false;
}

/* The submission fault takes its prefix, rounded up to a chain's end, and
 * with it every PROVIDE of the batch, then refuses the rest; the call does
 * not wait. */
static int hook_submit(void *ctx, const struct vsr_io_sqe *sqes, uint32_t count,
                       uint32_t *taken, uint32_t want, uint64_t min_wait_ns,
                       uint64_t deadline_ns)
{
    struct iow_hook *h = ctx;
    struct vsr_io_sqe part[IOW_BATCH];
    uint32_t take;
    uint32_t n;

    h->submits++;
    if (h->fail_submit == 0 || !engine_batch(sqes, count)) {
        return hook_pass(h, sqes, count, taken, want, min_wait_ns, deadline_ns);
    }
    CHECK(count <= IOW_BATCH);
    take = h->fail_take < count ? h->fail_take : count;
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
        CHECK(hook_pass(h, part, n, NULL, 0, 0, 0) == 0);
    }
    h->refused++;
    if (taken != NULL) {
        *taken = take;
    }
    return h->fail_submit;
}

static uint32_t hook_reap(void *ctx, struct vsr_io_cqe *cqes, uint32_t capacity)
{
    struct iow_hook *h = ctx;
    uint32_t n = 0;
    uint32_t got;
    uint32_t kept = 0;

    if ((!h->holding || h->reverse) && h->held_count > 0) {
        uint32_t take = h->held_count < capacity ? h->held_count : capacity;

        if (h->reverse) {
            /* Newest first. */
            for (uint32_t i = 0; i < take; ++i) {
                cqes[i] = h->held[h->held_count - 1 - i];
            }
        } else {
            memcpy(cqes, h->held, (size_t)take * sizeof(*cqes));
            memmove(h->held, h->held + take,
                    (size_t)(h->held_count - take) * sizeof(h->held[0]));
        }
        h->held_count -= take;
        h->reverse = false;
        n = take;
    }
    got = h->inner.ops->reap(h->inner.ctx, cqes + n, capacity - n);
    for (uint32_t i = n; i < n + got; ++i) {
        struct vsr_io_cqe cqe = cqes[i];
        struct iow_mark *mark = mark_find(h, cqe.user_data);
        bool last = (cqe.flags & VSR_IO_CQE_MORE) == 0;

        if (mark != NULL) {
            switch (mark->action) {
            case IOW_FAIL:
                if (cqe.result >= 0 && (cqe.flags & VSR_IO_CQE_NOTIF) == 0) {
                    cqe.result = mark->result;
                }
                if (last) {
                    mark_drop(h, mark);
                }
                break;
            case IOW_FAIL_CHAINED:
                /* Its own completion. A record of the chain that a failed
                 * one before it cancelled never ran: its -ECANCELED passes,
                 * marked or not. */
                if (cqe.result != -ECANCELED) {
                    cqe.result = mark->result;
                }
                mark_drop(h, mark);
                break;
            case IOW_HOLD:
            default:
                if (h->holding || h->held_count > 0) {
                    CHECK(h->held_count < IOW_HELD);
                    h->held[h->held_count++] = cqe;
                    if (last) {
                        mark_drop(h, mark);
                    }
                    continue;
                }
                if (last) {
                    mark_drop(h, mark);
                }
                break;
            }
        }
        cqes[n + kept] = cqe;
        kept++;
    }
    return n + kept;
}

static int hook_register_files(void *ctx, uint32_t slots)
{
    struct iow_hook *h = ctx;

    return h->inner.ops->register_files(h->inner.ctx, slots);
}

static int hook_update_file(void *ctx, uint32_t slot, int fd)
{
    struct iow_hook *h = ctx;

    return h->inner.ops->update_file(h->inner.ctx, slot, fd);
}

static int hook_register_buffers(void *ctx, uint32_t regions)
{
    struct iow_hook *h = ctx;

    return h->inner.ops->register_buffers(h->inner.ctx, regions);
}

static int hook_update_buffer(void *ctx, uint32_t index,
                              const struct vsr_io_region *region)
{
    struct iow_hook *h = ctx;
    int rc = h->inner.ops->update_buffer(h->inner.ctx, index, region);

    if (rc != 0) {
        fprintf(stderr, "update_buffer %u %p %zu: %d\n", index,
                region != NULL ? region->base : NULL,
                region != NULL ? region->size : 0, rc);
    }
    return rc;
}

static int hook_buffer_ring(void *ctx, uint16_t group, uint32_t entries,
                            uint32_t flags, const struct vsr_io_region *memory)
{
    struct iow_hook *h = ctx;
    int rc =
        h->inner.ops->buffer_ring(h->inner.ctx, group, entries, flags, memory);

    if (rc != 0) {
        fprintf(stderr, "buffer_ring %u %u %u: %d\n", group, entries, flags,
                rc);
    }
    return rc;
}

static int hook_provide(void *ctx, uint16_t group,
                        const struct vsr_io_buffer *buffers, uint32_t count)
{
    struct iow_hook *h = ctx;

    return h->inner.ops->provide(h->inner.ctx, group, buffers, count);
}

static void hook_wake(void *ctx)
{
    struct iow_hook *h = ctx;

    h->inner.ops->wake(h->inner.ctx);
}

static const struct vsr_io_executor_ops hook_ops = {hook_now,
                                                    hook_random,
                                                    hook_submit,
                                                    hook_reap,
                                                    hook_register_files,
                                                    hook_update_file,
                                                    hook_register_buffers,
                                                    hook_update_buffer,
                                                    hook_buffer_ring,
                                                    hook_provide,
                                                    hook_wake};

void iow_rule(struct iow_node *n, iow_match match, void *ctx, uint32_t action,
              int32_t result, uint32_t count)
{
    for (uint32_t r = 0; r < IOW_RULES; ++r) {
        struct iow_rule *rule = &n->hook.rules[r];

        if (rule->count == 0) {
            rule->match = match;
            rule->ctx = ctx;
            rule->action = action;
            rule->result = result;
            rule->count = count;
            rule->hits = 0;
            if (action == IOW_HOLD) {
                n->hook.holding = true;
            }
            return;
        }
    }
    CHECK(false);
}

void iow_rules_clear(struct iow_node *n)
{
    memset(n->hook.rules, 0, sizeof(n->hook.rules));
}

void iow_fail_submit(struct iow_node *n, int error, uint32_t take)
{
    CHECK(error <= 0);
    n->hook.fail_submit = error;
    n->hook.fail_take = take;
}

uint32_t iow_rule_hits(const struct iow_node *n)
{
    uint32_t hits = 0;

    for (uint32_t r = 0; r < IOW_RULES; ++r) {
        hits += n->hook.rules[r].hits;
    }
    return hits;
}

void iow_release_held(struct iow_node *n)
{
    n->hook.holding = false;
}

void iow_release_held_reversed(struct iow_node *n)
{
    n->hook.reverse = true;
}

void iow_hold(struct iow_node *n)
{
    n->hook.holding = true;
}

/* -------------------------------------------------------------------------
 * Executors
 * ---------------------------------------------------------------------- */

static uint32_t table_slots(void)
{
    return IOW_FILE_SLOT_BASE + iow.io_limits.file_slots + 8u;
}

static uint32_t table_regions(void)
{
    return IOW_REGION_BASE + 1u + IOW_REPLICAS;
}

static struct vsr_io_address unix_address(uint32_t index)
{
    struct vsr_io_address address;
    struct sockaddr_un *un = (struct sockaddr_un *)(void *)&address.sockaddr;
    int length;

    memset(&address, 0, sizeof(address));
    un->sun_family = AF_UNIX;
    /* Abstract: a leading NUL, private to this process's run. */
    length = snprintf(un->sun_path + 1, sizeof(un->sun_path) - 1,
                      "vsr-iow-%ld-%u", (long)getpid(), index);
    CHECK(length > 0);
    address.length = (uint32_t)(offsetof(struct sockaddr_un, sun_path) + 1u +
                                (size_t)length);
    return address;
}

static int ring_open(struct iow_node *n)
{
    struct vsr_io_uring_options o;
    struct vsr_io_need need;
    size_t size;
    int rc;

    memset(&o, 0, sizeof(o));
    o.sq_entries = 128;
    o.cq_entries = 1024;
    o.file_slots = table_slots();
    o.buffer_regions = table_regions();
    o.sqpoll_cpu = UINT32_MAX;
    CHECK(vsr_io_uring_layout(&o, &need) == VSR_OK);
    size = (need.size + need.alignment - 1) & ~(need.alignment - 1);
    n->ring_memory = aligned_alloc(need.alignment, size);
    CHECK(n->ring_memory != NULL);
    rc = vsr_io_uring_init(n->ring_memory, need.size, &o, &n->base);
    if (rc != 0) {
        free(n->ring_memory);
        n->ring_memory = NULL;
    }
    return rc;
}

static void ring_close(struct iow_node *n)
{
    if (n->ring_memory != NULL) {
        vsr_io_uring_deinit(&n->base);
        free(n->ring_memory);
        n->ring_memory = NULL;
    }
}

/* The node's executor stack; the tables are registered as a process would
 * before the engine's init. */
static void node_executor(struct iow_node *n)
{
    struct vsr_io_executor below;

    if (iow.backend == IOW_SIM) {
        n->base = vsr_sim_executor(iow.sim, n->index);
        CHECK(n->base.ops != NULL);
    } else {
        CHECK(ring_open(n) == 0);
    }
    below = n->base;
    if (n->use_faulty) {
        n->faulty = &faulty_memory[n->index];
        faulty_executor_init(n->faulty, &n->base, &n->faulty_options);
        below = faulty_executor_handle(n->faulty);
    } else {
        n->faulty = NULL;
    }
    memset(&n->hook, 0, sizeof(n->hook));
    n->hook.inner = below;
    n->ex.ops = &hook_ops;
    n->ex.ctx = &n->hook;
    n->ex = pure_executor_init(&n->pure, n->ex, true);
    CHECK(n->ex.ops->register_files(n->ex.ctx, table_slots()) == 0);
    CHECK(n->ex.ops->register_buffers(n->ex.ctx, table_regions()) == 0);
}

void iow_node_faulty(uint32_t index, const struct faulty_executor_options *o)
{
    CHECK(index < iow.nodes);
    iow.node[index].use_faulty = o != NULL;
    if (o != NULL) {
        iow.node[index].faulty_options = *o;
    }
}

/* -------------------------------------------------------------------------
 * The world
 * ---------------------------------------------------------------------- */

static void trace_event(void *ctx, const struct vsr_sim_trace_event *event)
{
    (void)ctx;
    if (iow.watch.event != NULL && event->node == iow.watch.node &&
        (event->kind == VSR_SIM_TRACE_SUBMIT ||
         event->kind == VSR_SIM_TRACE_COMPLETE) &&
        VSR_IO_OWNER(event->user_data) == IOW_OWNER &&
        iow.watch.event(iow.watch.ctx, event)) {
        iow.watch.halted = true;
    }
    if (!iow.trace) {
        return;
    }
    fprintf(stderr,
            "trace t=%" PRIu64 " kind %u node %u peer %u op %u ud %" PRIx64
            " result %" PRId64 " bytes %" PRIu64 "\n",
            event->now_ns, event->kind, event->node, event->peer, event->opcode,
            event->user_data, event->result, event->bytes);
}

static const struct vsr_sim_trace world_trace = {NULL, trace_event};

/* operations, input_leases, pending_requests, pending_reads, transfers,
 * log_cache_entries, client_cache_entries, batch_entries, work_per_step,
 * command_bytes, result_bytes, manifest_bytes, message_bytes,
 * pinned_payload_bytes. */
static const struct vsr_limits default_limits = {
    32, 16, 8, 4, 2, 32, 16, 8, 64, 256, 64, 64, 4096, 65536};

static uint64_t round_up(uint64_t value, uint64_t multiple)
{
    return (value + multiple - 1) / multiple * multiple;
}

/* Store options for the world's limits and block size; write_behind 0
 * takes the default of eight blocks. */
static void store_sized(uint64_t write_behind)
{
    struct vsr_io_store_options *o = &iow.store;
    uint64_t max_record = 0;
    size_t segment_limit = 0;
    uint64_t header_bytes;
    uint32_t block = iow.block_bytes;

    CHECK(vsr_io_codec_record_limit(&iow.limits, &max_record) == VSR_OK);
    CHECK(vsr_io_codec_segment_limit(&iow.limits, &segment_limit) == VSR_OK);
    header_bytes = round_up(segment_limit, block);
    memset(o, 0, sizeof(*o));
    o->block_bytes = block;
    o->segments = iow.segments != 0 ? iow.segments : 2;
    o->max_segments = iow.segments != 0 ? iow.segments : 8;
    o->max_entries = iow.max_entries != 0 ? iow.max_entries : 256;
    o->max_clients = 8;
    o->inflight_writes = 2;
    o->segment_bytes = round_up(header_bytes + 8 * max_record, block);
    o->write_behind_bytes =
        write_behind != 0 ? write_behind : (uint64_t)8 * block;
    o->cache_bytes = round_up(o->write_behind_bytes + 2 * max_record +
                                  2 * header_bytes + block,
                              block);
    o->direct_io = 1;
    o->sync_mode = VSR_IO_SYNC_FDATASYNC;
    /* As few slots as an attach takes (decisions/log-room). */
    while (o->segments < o->max_segments &&
           vsr_io_store_check(o, &iow.limits, iow.io_limits.slab_bytes) ==
               VSR_ELIMIT) {
        o->segments++;
    }
}

static void default_store(void)
{
    store_sized(0);
}

/* Recomputes the store's derived sizes after a test changed the limits,
 * the block size or write_behind_bytes, keeping the test's policies. */
static void store_resize(void)
{
    struct vsr_io_store_options keep = iow.store;

    store_sized(keep.write_behind_bytes);
    iow.store.max_clients = keep.max_clients;
    iow.store.inflight_writes = keep.inflight_writes;
    iow.store.sync_mode = keep.sync_mode;
    iow.store.direct_io = keep.direct_io;
    iow.store.flush_interval_ns = keep.flush_interval_ns;
    iow.store.sync_delay_ns = keep.sync_delay_ns;
}

uint32_t iow_smallest_segments(void)
{
    const struct vsr_io_store_options keep = iow.store;
    const uint32_t segments = iow.segments;
    uint32_t smallest;

    iow.segments = 0;
    store_sized(keep.write_behind_bytes);
    smallest = iow.store.segments;
    iow.store = keep;
    iow.segments = segments;
    return smallest;
}

/* Whether a replica with the world's limits, these command and message
 * bytes, passes the slab rules (vsr-io.h: a frame fits one slab) and the
 * check of the store iow_replica_options would size for it. */
static bool command_fits(uint64_t command, uint64_t message)
{
    const struct vsr_io_store_options keep = iow.store;
    const struct vsr_limits limits = iow.limits;
    uint64_t frame = 0;
    bool fits;

    iow.limits.command_bytes = command;
    iow.limits.message_bytes = message;
    fits = vsr_io_codec_frame_limit(&iow.limits, &frame) == VSR_OK &&
           frame <= iow.io_limits.slab_bytes;
    if (fits) {
        store_resize();
        fits = vsr_io_store_check(&iow.store, &iow.limits,
                                  iow.io_limits.slab_bytes) == VSR_OK;
    }
    iow.store = keep;
    iow.limits = limits;
    return fits;
}

uint32_t iow_largest_command(uint32_t *message_bytes)
{
    const uint64_t manifest = iow.limits.manifest_bytes;
    uint32_t low = 8;
    uint32_t high = IOW_COMMAND_MAX;

    CHECK(message_bytes != NULL);
    if (!command_fits(low, low + manifest)) {
        *message_bytes = 0;
        return 0;
    }
    /* Each rule grows with the command: the largest that fits is between
     * low (fits) and high. */
    while (low < high) {
        uint32_t middle = low + (high - low + 1) / 2;

        if (command_fits(middle, middle + manifest)) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    CHECK(low + manifest <= UINT32_MAX);
    *message_bytes = (uint32_t)(low + manifest);
    return low;
}

static void world_defaults(uint32_t nodes, uint64_t seed)
{
    struct vsr_io_limits *l = &iow.io_limits;

    memset(&iow, 0, sizeof(iow));
    iow.seed = seed;
    iow.nodes = nodes;
    iow.incarnation = 1;
    iow.durability = VSR_DURABLE;
    iow.limits = default_limits;
    iow.block_bytes = 512;
    iow.heartbeat_ns = 10 * IOW_MS;
    iow.view_timeout_ns = 50 * IOW_MS;
    iow.retry_ns = 5 * IOW_MS;
    iow.transfer_timeout_ns = 100 * IOW_MS;
    iow.handshake_timeout_ns = 200 * IOW_MS;
    iow.stream_chunk_bytes = 1024;
    iow.trace = getenv("IOW_TRACE") != NULL;
    l->replicas = IOW_REPLICAS;
    l->nodes = IOW_NODES + 1;
    l->authorizations = 16;
    l->links = 8;
    l->link_queue = 8;
    l->streams = 4;
    l->stream_window = 2;
    l->events = 16;
    l->ops = 32;
    l->batch = BATCH;
    l->slabs = 128; /* The rule for IOW_REPLICAS replicas, with room. */
    l->slab_bytes = 16384;
    l->caller_slabs = 2;
    l->file_slots = 32;
    l->buffer_regions = 1 + IOW_REPLICAS;
    default_store();
    for (uint32_t i = 0; i < nodes; ++i) {
        iow.node[i].index = i;
    }
    for (uint32_t i = 0; i < 64; ++i) {
        client_numbers[i] = 0;
    }
    /* Once: a sweep opens thousands of worlds. */
    for (uint32_t i = 0; !file_bytes_ready && i < IOW_FILE_BYTES; ++i) {
        file_bytes[i] = iow_pattern_byte(IOW_FILE_SEED, i);
    }
    for (uint32_t i = 0; !file_bytes_ready && i < sizeof(command_pattern);
         ++i) {
        command_pattern[i] = iow_pattern_byte(COMMAND_PATTERN_SEED, i);
    }
    file_bytes_ready = true;
}

void iow_open_sim(uint32_t nodes, uint64_t seed,
                  const struct vsr_sim_faults *faults)
{
    iow_open_sim_sized(nodes, seed, faults, 512);
}

void iow_open_sim_sized(uint32_t nodes, uint64_t seed,
                        const struct vsr_sim_faults *faults,
                        uint32_t block_bytes)
{
    struct vsr_sim_options *options = &iow.sim_options;

    CHECK(nodes <= IOW_NODES);
    CHECK(block_bytes >= 512 && block_bytes <= 4096 &&
          (block_bytes & (block_bytes - 1)) == 0);
    world_defaults(nodes, seed);
    iow.backend = IOW_SIM;
    iow.block_bytes = block_bytes;
    default_store();
    memset(options, 0, sizeof(*options));
    options->seed = seed;
    options->nodes = nodes;
    options->block_bytes = iow.block_bytes;
    options->file_slots = table_slots();
    options->buffer_regions = table_regions();
    if (faults != NULL) {
        options->faults = *faults;
    } else {
        options->faults.disk.latency_min_ns = 1000;
        options->faults.disk.latency_max_ns = 20000;
        options->faults.disk.fsync_min_ns = 1000;
        options->faults.disk.fsync_max_ns = 50000;
        options->faults.disk.unsynced_keep_ppm = 1000000;
        options->faults.network.delay_min_ns = 1000;
        options->faults.network.delay_max_ns = 50000;
        options->faults.network.stall_reset_ns = 100 * IOW_MS;
        options->faults.network.connect_timeout_ns = 100 * IOW_MS;
    }
    CHECK(vsr_sim_create(options, &iow.sim) == 0);
    if (iow.trace) {
        vsr_sim_set_trace(iow.sim, &world_trace);
    }
    for (uint32_t i = 0; i < nodes; ++i) {
        iow.node[i].address = vsr_sim_address(iow.sim, i, (uint16_t)PORT);
    }
}

bool iow_open_uring(uint32_t nodes, uint64_t seed)
{
    struct iow_node probe;
    int rc;

    CHECK(nodes <= IOW_NODES);
    world_defaults(nodes, seed);
    iow.backend = IOW_URING;
    /* Real files: whole 4 KiB blocks for O_DIRECT on any device. A record
     * fits one slab after two blocks of alignment, so the slabs double. */
    iow.block_bytes = 4096;
    iow.io_limits.slab_bytes = 32768;
    default_store();
    memset(&probe, 0, sizeof(probe));
    rc = ring_open(&probe);
    if (rc != 0) {
        fprintf(stderr, "no ring: %s\n", strerror(-rc));
        return false;
    }
    ring_close(&probe);
    (void)snprintf(iow.directory, sizeof(iow.directory), "iow.%ld.XXXXXX",
                   (long)getpid());
    CHECK(mkdtemp(iow.directory) != NULL);
    for (uint32_t i = 0; i < nodes; ++i) {
        iow.node[i].address = unix_address(i);
    }
    return true;
}

static int remove_entry(const char *path, const struct stat *st, int flag,
                        struct FTW *ftw)
{
    (void)st;
    (void)flag;
    (void)ftw;
    return remove(path);
}

struct iow_histories {
    struct iow_histories *next;
    struct vsr_id cluster;
    struct history_lineage lineage;
    struct iow_history *numbers;
};

/* Destroys the state that a replica's iow.application created. */
static void state_drop(struct iow_app *app)
{
    if (app->application != NULL) {
        app->application->destroy(app->state);
    }
    app->application = NULL;
    app->state = NULL;
}

void iow_close(void)
{
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];

        for (uint32_t r = 0; r < IOW_REPLICAS; ++r) {
            state_drop(&n->apps[r]);
        }
        if (iow.backend == IOW_URING) {
            ring_close(n);
        }
    }
    if (iow.backend == IOW_SIM) {
        vsr_sim_destroy(iow.sim);
    } else if (iow.directory[0] != '\0') {
        CHECK(nftw(iow.directory, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
    }
    for (uint32_t i = 0; i < iow.images_count; ++i) {
        free(iow.images[i].bytes);
    }
    free(iow.images);
    while (iow.histories != NULL) {
        struct iow_histories *cluster = iow.histories;
        iow.histories = cluster->next;
        while (cluster->numbers != NULL) {
            struct iow_history *number = cluster->numbers;
            cluster->numbers = number->next;
            free(number);
        }
        free(cluster->lineage.reports);
        free(cluster);
    }
    memset(&iow, 0, sizeof(iow));
}

/* -------------------------------------------------------------------------
 * Engines
 * ---------------------------------------------------------------------- */

struct vsr_io_options iow_engine_options(struct iow_node *n)
{
    struct vsr_io_options options;

    memset(&options, 0, sizeof(options));
    options.executor = n->ex;
    options.node = n->index + 1;
    options.listen = &n->address;
    options.listen_count = 1;
    options.handshake = VSR_IO_HANDSHAKE_TRUSTED;
    options.limits = iow.io_limits;
    options.file_slot_base = IOW_FILE_SLOT_BASE;
    options.buffer_region_base = IOW_REGION_BASE;
    options.buffer_group = IOW_GROUP;
    options.owner = IOW_OWNER;
    options.nodelay = 1;
    options.connect_backoff_ns = IOW_MS;
    options.handshake_timeout_ns = iow.handshake_timeout_ns;
    options.idle_timeout_ns = 0;
    options.send_coalesce_bytes = 65536;
    options.zero_copy_bytes = 4096;
    options.stream_chunk_bytes = iow.stream_chunk_bytes;
    return options;
}

static void node_reset(struct iow_node *n)
{
    n->pending_count = 0;
    n->hold_ops = 0;
    memset(n->rstreams, 0, sizeof(n->rstreams));
    for (uint32_t i = 0; i < IOW_STREAMS; ++i) {
        memset(&n->sstreams[i], 0, sizeof(n->sstreams[i]));
        n->sstreams[i].buffer = stream_memory[n->index][i];
    }
    n->stream_serves = n->stream_ends = n->stream_data = 0;
    n->stream_written = 0;
    n->handshakes = n->links_wanted = 0;
    n->hold_serve = n->hold_data = false;
    n->held_data_count = 0;
    n->busy = true;
    n->deadline = 0;
    n->kept_count = 0;
    n->refusals = 0;
    n->retry_at = 0;
    n->file_ready = false;
    for (uint32_t r = 0; r < IOW_REPLICAS; ++r) {
        struct iow_app *app = &n->apps[r];

        app->node = n;
        app->index = r;
        app->attached = false;
        app->replica = NULL;
        memset(app->leases, 0, sizeof(app->leases));
        memset(&app->fetch, 0, sizeof(app->fetch));
        app->hold_apply = false;
        app->held_apply = 0;
        if (app->next_route == 0) {
            app->next_route = 1;
        }
    }
}

static void node_tables(struct iow_node *n)
{
    for (uint32_t j = 0; j < iow.nodes; ++j) {
        if (j != n->index) {
            CHECK(PURE(n, vsr_io_node_set(n->io, j + 1,
                                          &iow.node[j].address)) == VSR_OK);
        }
    }
    for (uint32_t a = 0; a < iow.authorizations_count; ++a) {
        const struct iow_authorization *auth = &iow.authorizations[a];

        if (auth->node != n->index + 1) {
            CHECK(PURE(n, vsr_io_authorize(n->io, auth->cluster, auth->replica,
                                           auth->node)) == VSR_OK);
        }
    }
}

static void engine_init(struct iow_node *n, const struct vsr_io_options *custom)
{
    struct vsr_io_layout layout;
    struct vsr_io_region metadata;
    struct vsr_io_region payload;
    struct vsr_io_options options;

    node_executor(n);
    options = custom != NULL ? *custom : iow_engine_options(n);
    options.executor = n->ex;
    options.listen = &n->address;
    n->options = options;
    n->options.listen = &n->address;
    CHECK(vsr_io_layout(&options, &layout) == VSR_OK);
    CHECK(layout.metadata.size <= ENGINE_BYTES);
    CHECK(layout.payload.size <= PAYLOAD_BYTES);
    metadata.base = bank(BANK_ENGINE, n->index, n->bank, 0);
    metadata.size = layout.metadata.size;
    payload.base = bank(BANK_PAYLOAD, n->index, n->bank, 0);
    payload.size = layout.payload.size;
    {
        int rc = vsr_io_init(&options, &metadata, &payload, &n->io);

        if (rc != VSR_OK) {
            fprintf(stderr, "node %u: vsr_io_init %d (%s)\n", n->index, rc,
                    rc < 0 && rc > -4096 ? strerror(-rc) : "");
        }
        CHECK(rc == VSR_OK);
    }
    n->open = true;
    n->crashed = false;
    n->incarnation++;
    node_reset(n);
}

struct iow_node *iow_node_open_with(uint32_t index,
                                    const struct vsr_io_options *options)
{
    struct iow_node *n = &iow.node[index];

    CHECK(index < iow.nodes && !n->open);
    engine_init(n, options);
    node_tables(n);
    return n;
}

struct iow_node *iow_node_open(uint32_t index)
{
    return iow_node_open_with(index, NULL);
}

void iow_authorize(struct vsr_id cluster, uint64_t replica, uint64_t node)
{
    CHECK(iow.authorizations_count < 32);
    iow.authorizations[iow.authorizations_count].cluster = cluster;
    iow.authorizations[iow.authorizations_count].replica = replica;
    iow.authorizations[iow.authorizations_count].node = node;
    iow.authorizations_count++;
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];

        if (n->open && node != i + 1) {
            CHECK(PURE(n, vsr_io_authorize(n->io, cluster, replica, node)) ==
                  VSR_OK);
        }
    }
}

void iow_mesh(uint32_t count, struct vsr_id cluster)
{
    for (uint32_t j = 0; j < count; ++j) {
        iow_authorize(cluster, j + 1, j + 1);
    }
}

bool iow_node_closed(void *node)
{
    const struct iow_node *n = node;
    struct vsr_io_stats stats;

    vsr_io_get_stats(n->io, &stats);
    return stats.closed != 0;
}

void iow_close_io(struct iow_node *n)
{
    CHECK(PURE(n, vsr_io_close(n->io)) == VSR_OK);
    vsr_io_wake(n->io);
}

void iow_close_node(struct iow_node *n)
{
    iow_close_io(n);
    if (!iow_run_until(iow_node_closed, n, 5000 * IOW_MS)) {
        iow_dump_node(n);
        CHECK(false);
    }
    CHECK(vsr_io_deinit(n->io) == VSR_OK);
    n->open = false;
    if (iow.backend == IOW_URING) {
        ring_close(n);
    }
}

/* -------------------------------------------------------------------------
 * Crash and restart
 * ---------------------------------------------------------------------- */

void iow_crash(struct iow_node *n)
{
    CHECK(n->open);
    if (iow.backend == IOW_SIM) {
        /* The sim verifies what the executor still references: the
         * engine's memory is still valid here, and abandoned after. */
        vsr_sim_crash(iow.sim, n->index);
    } else {
        ring_close(n);
    }
    n->open = false;
    n->crashed = true;
    n->io = NULL;
    for (uint32_t r = 0; r < IOW_REPLICAS; ++r) {
        struct iow_app *app = &n->apps[r];

        app->attached = false;
        app->replica = NULL;
        if (app->application != NULL) {
            app->application->reset(app->state);
        }
        /* W7: only a SNAPSHOT_SYNC put an image on the application's
         * media. */
        for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
            if (!app->snapshots[i].synced) {
                app->snapshots[i].used = false;
            }
        }
    }
    node_reset(n);
}

/* On a ring the crashed listener closes asynchronously; its abstract name
 * is free once a bind succeeds. */
static void wait_address(const struct iow_node *n)
{
    for (uint32_t i = 0; i < 5000; ++i) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int rc;
        int error;

        CHECK(fd >= 0);
        rc = bind(fd, (const struct sockaddr *)&n->address.sockaddr,
                  (socklen_t)n->address.length);
        error = rc == 0 ? 0 : errno;
        CHECK(close(fd) == 0);
        if (rc == 0) {
            return;
        }
        CHECK(error == EADDRINUSE);
        CHECK(usleep(1000) == 0);
    }
    CHECK(false);
}

void iow_restart(struct iow_node *n)
{
    CHECK(n->crashed && !n->open);
    if (iow.backend == IOW_SIM) {
        struct vsr_io_executor fresh = vsr_sim_restart(iow.sim, n->index);

        CHECK(fresh.ops != NULL);
    } else {
        wait_address(n);
    }
    n->bank = (n->bank + 1) % BANKS;
    engine_init(n, &n->options);
    node_tables(n);
}

void iow_watch(struct iow_node *n, iow_event event, void *ctx)
{
    CHECK(iow.backend == IOW_SIM && event != NULL && iow.watch.event == NULL);
    iow.watch.event = event;
    iow.watch.ctx = ctx;
    iow.watch.node = n->index;
    iow.watch.halted = false;
    vsr_sim_set_trace(iow.sim, &world_trace);
}

void iow_watch_end(void)
{
    memset(&iow.watch, 0, sizeof(iow.watch));
    vsr_sim_set_trace(iow.sim, iow.trace ? &world_trace : NULL);
}

/* -------------------------------------------------------------------------
 * Leases and events
 * ---------------------------------------------------------------------- */

static struct iow_lease *lease_take(struct iow_app *app)
{
    for (uint32_t i = 0; i < IOW_LEASES; ++i) {
        struct iow_lease *slot = &app->leases[i];

        if (slot->id == 0) {
            memset(slot, 0, sizeof(*slot));
            slot->id = lease_counter++;
            return slot;
        }
    }
    CHECK(false);
    return NULL;
}

static unsigned char *lease_bytes(const struct iow_app *app,
                                  const struct iow_lease *slot)
{
    return lease_memory[app->node->index][app->index][slot - app->leases];
}

uint32_t iow_leases_out(const struct iow_app *app)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < IOW_LEASES; ++i) {
        count += app->leases[i].id != 0 ? 1u : 0u;
    }
    return count;
}

static void lease_release(struct iow_app *app, uint64_t id)
{
    for (uint32_t i = 0; i < IOW_LEASES; ++i) {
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

void iow_lease_forget(struct iow_app *app, uint64_t id)
{
    for (uint32_t i = 0; i < IOW_LEASES; ++i) {
        if (app->leases[i].id == id) {
            app->leases[i].id = 0;
            return;
        }
    }
    CHECK(false);
}

int iow_submit(struct iow_node *n, const struct vsr_io_event *events,
               uint32_t count, uint32_t *consumed)
{
    return PURE(n, vsr_io_submit(n->io, events, count, consumed));
}

void iow_queue(struct iow_node *n, const struct vsr_io_event *event)
{
    CHECK(n->open);
    CHECK(n->pending_count < IOW_PENDING);
    n->pending[n->pending_count++] = *event;
    vsr_io_wake(n->io);
}

void iow_core_event(struct iow_app *app, uint32_t type, int32_t status,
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
    iow_queue(app->node, &event);
}

static void complete_op(struct iow_app *app, uint64_t id, int32_t status)
{
    iow_core_event(app, VSR_EVENT_COMPLETE, status, id, NULL, 0);
}

void iow_make_request(struct iow_app *app, uint64_t client, uint64_t number,
                      struct vsr_io_event *out)
{
    struct iow_lease *slot = lease_take(app);
    uint64_t route = app->next_route++;
    uint32_t size = iow.request_bytes != 0 ? iow.request_bytes : 8;
    struct vsr_id id = iow_client(client);

    CHECK(size >= 8 && size <= IOW_COMMAND_MAX &&
          size <= app->options.core.limits.command_bytes);
    put64(slot->bytes, number);
    slot->spans[0].data = slot->bytes;
    slot->spans[0].size = 8;
    slot->blob.spans = slot->spans;
    slot->blob.size = size;
    slot->blob.count = 1;
    if (size > 8) {
        /* The rest: the pattern at an offset of the client and number. */
        uint64_t offset =
            mix(id.hi ^ mix(id.lo ^ mix(number))) % IOW_COMMAND_MAX;

        slot->spans[1].data = command_pattern + offset;
        slot->spans[1].size = size - 8;
        slot->blob.count = 2;
    }
    slot->request.id.client = id;
    slot->request.id.number = number;
    slot->request.epoch = app->status.epoch;
    slot->request.type = VSR_REQUEST_COMMAND;
    slot->request.body = &slot->blob;
    memset(out, 0, sizeof(*out));
    out->replica = app->replica;
    out->kind = VSR_IO_EVENT_CORE;
    out->event.type = VSR_EVENT_REQUEST;
    out->event.id = route;
    out->event.data = &slot->request;
    out->event.lease = slot->id;
}

uint64_t iow_request(struct iow_app *app, uint64_t client, uint64_t number)
{
    struct vsr_io_event event;

    iow_make_request(app, client, number, &event);
    iow_queue(app->node, &event);
    return event.event.id;
}

uint64_t iow_submit_request(struct iow_app *app,
                            const struct vsr_request *request)
{
    const struct vsr_blob *body = request->body;
    struct iow_lease *slot = lease_take(app);
    unsigned char *bytes = lease_bytes(app, slot);
    uint64_t route = app->next_route++;
    size_t filled = 0;

    CHECK(request->type == VSR_REQUEST_COMMAND && body != NULL);
    CHECK(body->size <= IOW_BODY_MAX &&
          body->size <= app->options.core.limits.command_bytes);
    for (uint32_t i = 0; i < body->count; ++i) {
        CHECK(body->spans[i].size <= body->size - filled);
        memcpy(bytes + filled, body->spans[i].data, body->spans[i].size);
        filled += body->spans[i].size;
    }
    CHECK(filled == body->size);
    if (filled > 0) {
        slot->spans[0].data = bytes;
        slot->spans[0].size = filled;
        slot->blob.spans = slot->spans;
        slot->blob.size = filled;
        slot->blob.count = 1;
    }
    slot->request = *request;
    slot->request.body = &slot->blob;
    iow_core_event(app, VSR_EVENT_REQUEST, 0, route, &slot->request, slot->id);
    return route;
}

uint64_t iow_client_query(struct iow_app *app, struct vsr_id client)
{
    struct iow_lease *slot = lease_take(app);
    uint64_t route = app->next_route++;

    slot->request.id.client = client;
    iow_core_event(app, VSR_EVENT_CLIENT_QUERY, 0, route,
                   &slot->request.id.client, slot->id);
    return route;
}

uint64_t iow_read_barrier(struct iow_app *app,
                          const struct vsr_read_barrier *barrier)
{
    struct iow_lease *slot = lease_take(app);
    uint64_t cookie = app->next_route++;

    slot->barrier = *barrier;
    iow_core_event(app, VSR_EVENT_READ, 0, cookie, &slot->barrier, slot->id);
    return cookie;
}

uint64_t iow_read(struct iow_app *app, uint64_t min_op, uint32_t consistency)
{
    const struct vsr_read_barrier barrier = {
        .min_op = min_op,
        .deadline_ns = VSR_NO_DEADLINE,
        .consistency = consistency,
    };

    return iow_read_barrier(app, &barrier);
}

/* `to` is a copy of `from`, its members in `members`, an array of
 * IOW_MEMBERS. */
static void membership_copy(struct vsr_membership *to,
                            struct vsr_member *members,
                            const struct vsr_membership *from)
{
    CHECK(from->count >= 1 && from->count <= IOW_MEMBERS);
    memcpy(members, from->members, from->count * sizeof(members[0]));
    *to = *from;
    to->members = members;
}

/* Members 1..count in `members`, an array of IOW_MEMBERS: all FULL, f =
 * (count - 1) / 2, in `epoch`. */
static struct vsr_membership membership_first(struct vsr_member *members,
                                              uint64_t epoch, uint32_t count)
{
    struct vsr_membership first;

    CHECK(count <= IOW_MEMBERS);
    memset(&first, 0, sizeof(first));
    for (uint32_t i = 0; i < count; ++i) {
        members[i].id = i + 1;
        members[i].role = VSR_MEMBER_FULL;
        members[i].reserved = 0;
    }
    first.epoch = epoch;
    first.members = members;
    first.count = count;
    first.faults = (count - 1) / 2;
    return first;
}

uint64_t iow_reconfigure_to(struct iow_app *app, uint64_t client,
                            uint64_t number, const struct vsr_membership *to)
{
    struct iow_lease *slot = lease_take(app);
    uint64_t route = app->next_route++;

    CHECK(to->epoch >= 1);
    membership_copy(&slot->membership, slot->members, to);
    slot->request.id.client = iow_client(client);
    slot->request.id.number = number;
    slot->request.epoch = to->epoch - 1;
    slot->request.type = VSR_REQUEST_RECONFIGURE;
    slot->request.body = &slot->membership;
    iow_core_event(app, VSR_EVENT_REQUEST, 0, route, &slot->request, slot->id);
    return route;
}

uint64_t iow_reconfigure(struct iow_app *app, uint64_t client, uint64_t number,
                         uint64_t epoch, uint32_t count)
{
    struct vsr_member members[IOW_MEMBERS];
    const struct vsr_membership to = membership_first(members, epoch, count);

    return iow_reconfigure_to(app, client, number, &to);
}

/* -------------------------------------------------------------------------
 * The application
 * ---------------------------------------------------------------------- */

static struct iow_app *app_of(struct iow_node *n,
                              const struct vsr_io_replica *replica)
{
    for (uint32_t r = 0; r < IOW_REPLICAS; ++r) {
        if (n->apps[r].attached && n->apps[r].replica == replica) {
            return &n->apps[r];
        }
    }
    return NULL;
}

static struct iow_histories *histories_find(struct vsr_id cluster)
{
    for (struct iow_histories *h = iow.histories; h != NULL; h = h->next) {
        if (id_equal(h->cluster, cluster))
            return h;
    }
    return NULL;
}

static struct iow_history *history_find(const struct iow_histories *cluster,
                                        uint32_t restart)
{
    for (struct iow_history *h = cluster->numbers; h != NULL; h = h->next) {
        if (h->restart == restart)
            return h;
    }
    return NULL;
}

static bool same_reply_request(const struct iow_reply_record *a,
                               const struct iow_reply_record *b)
{
    return id_equal(a->cluster, b->cluster) && id_equal(a->client, b->client) &&
           a->number == b->number;
}

static void reply_agrees(const struct iow_histories *cluster,
                         const struct iow_reply_record *a,
                         const struct iow_reply_record *b)
{
    const uint64_t shared =
        history_prefix(&cluster->lineage, a->restart, b->restart);
    if (a->op > shared && b->op > shared)
        return;
    if (a->op != b->op || a->result != b->result) {
        fprintf(stderr,
                "request %" PRIu64 "/%" PRIu64 " replied op %" PRIu64
                " result hash %" PRIx64 " in restart %" PRIu32
                ", against op %" PRIu64 " result hash %" PRIx64
                " in restart %" PRIu32 "\n",
                a->client.lo, a->number, a->op, a->result, a->restart, b->op,
                b->result, b->restart);
        CHECK(false);
    }
}

/* Compare the observations after an op, and fill any gaps in either copy.
 * An INSTALL can supply a digest without the identity of the request. */
static void history_copy(struct iow_history *a, struct iow_history *b,
                         uint64_t op)
{
    if (a->known[op] && b->known[op]) {
        CHECK(a->digest[op] == b->digest[op]);
    } else if (a->known[op]) {
        b->known[op] = 1;
        b->digest[op] = a->digest[op];
    } else if (b->known[op]) {
        a->known[op] = 1;
        a->digest[op] = b->digest[op];
    }
    if (a->request_known[op] && b->request_known[op]) {
        CHECK(a->client[op] == b->client[op] && a->number[op] == b->number[op]);
    } else if (a->request_known[op]) {
        b->request_known[op] = 1;
        b->client[op] = a->client[op];
        b->number[op] = a->number[op];
    } else if (b->request_known[op]) {
        a->request_known[op] = 1;
        a->client[op] = b->client[op];
        a->number[op] = b->number[op];
    }
}

/* Observations need a table even before there is an installed report for
 * their number. A staged hard state cannot establish the shared prefix. */
static struct iow_history *history_number(struct vsr_id id, uint32_t restart)
{
    struct iow_histories *cluster = histories_find(id);
    if (cluster == NULL) {
        cluster = calloc(1, sizeof(*cluster));
        CHECK(cluster != NULL);
        cluster->cluster = id;
        cluster->next = iow.histories;
        iow.histories = cluster;
    }
    struct iow_history *history = history_find(cluster, restart);
    if (history == NULL) {
        history = calloc(1, sizeof(*history));
        CHECK(history != NULL);
        history->restart = restart;
        history->next = cluster->numbers;
        cluster->numbers = history;
    }
    return history;
}

static void history_report(struct vsr_id id, struct history_report report)
{
    (void)history_number(id, report.number);
    struct iow_histories *cluster = histories_find(id);
    if (!history_report_add(&cluster->lineage, report))
        return;
    /* A first report may connect earlier observations made by isolated
     * replicas in either order. The shared relation includes transitive
     * links, so one pass fills all copies and detects all contradictions. */
    for (struct iow_history *a = cluster->numbers; a != NULL; a = a->next) {
        for (struct iow_history *b = a->next; b != NULL; b = b->next) {
            const uint64_t through =
                history_prefix(&cluster->lineage, a->restart, b->restart);
            for (uint64_t op = 1; op <= through && op < IOW_HISTORY; op++)
                history_copy(a, b, op);
        }
    }
    for (uint32_t i = 0; i < iow.replies_count; i++) {
        const struct iow_reply_record *a = &iow.replies[i];
        if (!id_equal(a->cluster, id))
            continue;
        for (uint32_t j = i + 1; j < iow.replies_count; j++) {
            const struct iow_reply_record *b = &iow.replies[j];
            if (same_reply_request(a, b))
                reply_agrees(cluster, a, b);
        }
    }
}

static void observe_history(const struct iow_app *app)
{
    if (!app->attached)
        return;
    struct iow_history_watch *watch = history_watch(app);
    const struct vsr_io_store *store = &app->replica->store;
    const struct vsr_hard_state *hard = &store->hard;
    const uint32_t normal = VSR_VIEW_RESTART(hard->last_normal_view);
    if (store->restored != watch->restored) {
        const uint32_t view = VSR_VIEW_RESTART(hard->view);
        watch->restored = store->restored;
        watch->staged_restart =
            watch->restored != 0 && view > normal ? view : 0;
    }
    struct vsr_status status;
    vsr_io_replica_status(app->replica, &status, NULL);
    const struct vsr_id id = app->options.core.cluster;
    if (status.restart == 0) {
        CHECK(status.survived == 0);
        history_report(id, (struct history_report){0, 0, 0});
    } else if (status.restart == normal && watch->staged_restart <= normal &&
               VSR_VIEW_RESTART(hard->view) == normal && hard->partial == 0) {
        /* An interrupted restore may have cleared an old report. After
         * recovery the segment header can hide the RESTORE that did so. */
        CHECK(status.survived == hard->survived);
        history_report(
            id, (struct history_report){normal, hard->origin, status.survived});
    }
}

static uint32_t working_restart(const struct iow_app *app,
                                const struct vsr_snapshot_task *opening_image)
{
    struct vsr_status status;
    vsr_io_replica_status(app->replica, &status, NULL);
    const struct iow_history_watch *watch = history_watch(app);
    const struct vsr_io_store *store = &app->replica->store;
    /* The engine may ask for the recovery image before giving the hard
     * state to the core. Otherwise use the core's acknowledged frontier,
     * not the possibly newer contents of the store's packing buffer. */
    const uint64_t safe = opening_image ? opening_image->sequence
                          : app->options.core.durability == VSR_DURABLE
                              ? status.durable_sequence
                              : status.stored_sequence;
    const uint32_t normal = opening_image
                                ? VSR_VIEW_RESTART(store->hard.last_normal_view)
                                : status.restart;
    return watch->staged_restart > normal && watch->restored <= safe
               ? watch->staged_restart
               : normal;
}

/* The request an entry executes, and the digest after it, agree wherever the
 * position is shared. On INSTALL only the digest is supplied. */
static void history_check(struct iow_app *app, struct iow_history *h,
                          uint64_t op, uint64_t digest,
                          const struct vsr_entry *entry)
{
    if (!app->check_history || op >= IOW_HISTORY)
        return;
    if (h->known[op] && h->digest[op] != digest) {
        fprintf(stderr,
                "node %u replica %" PRIu64 " restart %" PRIu32
                ": digest at op %" PRIu64 " is %" PRIx64
                ", the history says %" PRIx64 "\n",
                app->node->index, app->options.core.replica, h->restart, op,
                digest, h->digest[op]);
        CHECK(false);
    }
    h->known[op] = 1;
    h->digest[op] = digest;
    if (entry != NULL) {
        if (h->request_known[op]) {
            CHECK(h->client[op] == entry->request.client.lo);
            CHECK(h->number[op] == entry->request.number);
        }
        h->request_known[op] = 1;
        h->client[op] = entry->request.client.lo;
        h->number[op] = entry->request.number;
    }
    const struct iow_histories *cluster =
        histories_find(app->options.core.cluster);
    for (struct iow_history *b = cluster->numbers; b != NULL; b = b->next) {
        if (b != h &&
            op <= history_prefix(&cluster->lineage, h->restart, b->restart))
            history_copy(h, b, op);
    }
}

/* An APPLY can continue an existing application across a change of number
 * only if its prefix survived; otherwise INSTALL must have supplied a base. */
static void application_history(struct iow_app *app, struct iow_history *h)
{
    if (app->application_restart == h->restart)
        return;
    const struct iow_histories *cluster =
        histories_find(app->options.core.cluster);
    CHECK(app->applied_op <= history_prefix(&cluster->lineage,
                                            app->application_restart,
                                            h->restart));
    app->application_restart = h->restart;
}

static uint64_t fold_entry(uint64_t digest, const struct vsr_entry *entry)
{
    const struct vsr_blob *body = entry->body;
    unsigned char head[32];

    put64(head, entry->op);
    put64(head + 8, entry->request.client.hi);
    put64(head + 16, entry->request.client.lo);
    put64(head + 24, entry->request.number);
    digest = fnv(digest == 0 ? FNV_BASIS : digest, head, sizeof(head));
    if (body != NULL) {
        for (uint32_t i = 0; i < body->count; ++i) {
            digest = fnv(digest, body->spans[i].data, body->spans[i].size);
        }
    }
    return digest;
}

static void complete_apply(struct iow_app *app, uint64_t id,
                           const struct vsr_apply *apply, uint32_t restart)
{
    struct iow_lease *slot = lease_take(app);
    const uint64_t limit = app->options.core.limits.result_bytes;
    const size_t capacity = limit < IOW_RESULT_MAX ? limit : IOW_RESULT_MAX;

    struct iow_history *h = history_number(app->options.core.cluster, restart);

    application_history(app, h);
    CHECK(apply->batch.count <= 16);
    for (uint32_t i = 0; i < apply->batch.count; ++i) {
        const struct vsr_entry *entry = &apply->batch.entries[i];
        struct vsr_value *value = &slot->values[i];
        unsigned char *result =
            lease_bytes(app, slot) + (size_t)i * IOW_RESULT_MAX;
        size_t length = 0;

        memset(value, 0, sizeof(*value));
        if (entry->op != app->applied_op + 1) {
            fprintf(stderr,
                    "node %u replica %" PRIu64 ": APPLY of op %" PRIu64
                    " after op %" PRIu64 "\n",
                    app->node->index, app->options.core.replica, entry->op,
                    app->applied_op);
            CHECK(false);
        }
        app->applied_op = entry->op;
        if (entry->type == VSR_REQUEST_COMMAND) {
            app->digest = fold_entry(app->digest, entry);
            app->commands++;
        }
        if (app->application != NULL) {
            value->code = app->application->apply(
                app->state, entry, (char *)result, capacity, &length);
            CHECK(length <= capacity);
        } else if (entry->type == VSR_REQUEST_COMMAND) {
            put64(result, app->digest);
            length = 8;
        }
        if (length > 0) {
            slot->result_spans[i].data = result;
            slot->result_spans[i].size = length;
            value->data.spans = &slot->result_spans[i];
            value->data.size = length;
            value->data.count = 1;
        }
        history_check(app, h, entry->op, app->digest, entry);
    }
    slot->applied.results = apply->batch.count > 0 ? slot->values : NULL;
    slot->applied.count = apply->batch.count;
    app->applies++;
    app->applied_entries += apply->batch.count;
    iow_core_event(app, VSR_EVENT_COMPLETE, VSR_IO_OK, id, &slot->applied,
                   slot->id);
}

/* The digest application's result is the digest after the reply's op, the
 * same on every replica. */
static void digest_check(const struct iow_app *app, const struct iow_history *h,
                         const struct vsr_reply *reply)
{
    const struct vsr_blob *blob = &reply->result.data;
    unsigned char bytes[8];
    size_t filled = 0;

    if (blob->size == 0) {
        return; /* A control entry's empty result. */
    }
    CHECK(blob->size == sizeof(bytes));
    for (uint32_t i = 0; i < blob->count; ++i) {
        size_t take = blob->spans[i].size;

        CHECK(take <= sizeof(bytes) - filled);
        memcpy(bytes + filled, blob->spans[i].data, take);
        filled += take;
    }
    CHECK(filled == sizeof(bytes));
    if (app->check_history && reply->op < IOW_HISTORY && h->known[reply->op]) {
        CHECK(h->digest[reply->op] == get64(bytes));
    }
}

/* Every reply to one executed request carries the same op, code and result
 * (exactly once). */
static void reply_check(const struct iow_app *app,
                        const struct vsr_reply *reply)
{
    const struct vsr_value *value = &reply->result;
    if ((reply->flags & VSR_REPLY_EXECUTED) == 0)
        return;
    struct vsr_status status;
    vsr_io_replica_status(app->replica, &status, NULL);
    const uint32_t restart = VSR_VIEW_RESTART(reply->view);
    CHECK(restart <= status.restart);
    const struct iow_history *h =
        history_number(app->options.core.cluster, restart);
    if (app->application == NULL)
        digest_check(app, h, reply);

    struct iow_reply_record record = {
        .cluster = app->options.core.cluster,
        .client = reply->request.client,
        .number = reply->request.number,
        .op = reply->op,
        .result = fnv(FNV_BASIS, &value->code, sizeof(value->code)),
        .restart = h->restart,
    };
    for (uint32_t i = 0; i < value->data.count; ++i)
        record.result = fnv(record.result, value->data.spans[i].data,
                            value->data.spans[i].size);
    const struct iow_histories *cluster = histories_find(record.cluster);
    bool known = false;
    for (uint32_t i = 0; i < iow.replies_count; ++i) {
        const struct iow_reply_record *earlier = &iow.replies[i];
        if (!same_reply_request(&record, earlier))
            continue;
        reply_agrees(cluster, &record, earlier);
        known |= record.restart == earlier->restart;
    }
    if (!known) {
        CHECK(iow.replies_count < sizeof(iow.replies) / sizeof(iow.replies[0]));
        iow.replies[iow.replies_count++] = record;
    }
}

static struct iow_snapshot *snapshot_find(struct iow_app *app, struct vsr_id id)
{
    for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
        if (app->snapshots[i].used && app->snapshots[i].fault == VSR_IO_OK &&
            id_equal(app->snapshots[i].id, id)) {
            return &app->snapshots[i];
        }
    }
    return NULL;
}

void iow_image_fault(struct iow_app *app, struct vsr_id id, int32_t status)
{
    struct iow_snapshot *s = snapshot_find(app, id);

    CHECK(app->node->crashed && s != NULL && s->synced);
    CHECK(status == VSR_IO_NOT_FOUND || status == VSR_IO_CORRUPT);
    s->fault = status;
}

/* The status iow_image_fault left for an INSTALL of `id`: the same for each
 * one, a restart's included, until a FETCH brings the image. */
static int32_t image_fault_of(const struct iow_app *app, struct vsr_id id)
{
    for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
        const struct iow_snapshot *s = &app->snapshots[i];

        if (s->used && s->fault != VSR_IO_OK && id_equal(s->id, id)) {
            return s->fault;
        }
    }
    return VSR_IO_OK;
}

/* W7: what installs or recovers a checkpoint finds its image held. */
static const struct iow_snapshot *
image_held(struct iow_app *app, struct vsr_id id, uint64_t op, const char *what)
{
    const struct iow_snapshot *s = snapshot_find(app, id);

    if (s == NULL || s->op != op) {
        fprintf(stderr,
                "node %u replica %" PRIu64
                ": the %s names checkpoint %016" PRIx64 "%016" PRIx64
                " at op %" PRIu64
                ", whose image the application doesn't hold\n",
                app->node->index, app->options.core.replica, what, id.hi, id.lo,
                op);
        CHECK(false);
    }
    return s;
}

/* What the store recovered, read after the poll that made it READY. The
 * core may have STOREd by then, but nothing of that is on media, so `durable`
 * is still what recovery found, and another checkpoint takes an op of the
 * application's first. */
static void recovery_check(struct iow_app *app)
{
    const struct vsr_io_store *store;

    if (!app->attached || app->recovered ||
        app->options.core.start_mode != VSR_START_RECOVER) {
        return;
    }
    store = &app->replica->store;
    if (store->state != VSR_IO_STORE_READY) {
        return;
    }
    app->recovered = true;
    app->recovered_sequence = store->durable;
    if (store->hard.role != VSR_MEMBER_FULL ||
        (store->anchor.id.hi == 0 && store->anchor.id.lo == 0)) {
        return;
    }
    app->recovered_checkpoint = store->anchor.id;
    app->recovered_checkpoint_op = store->anchor.op;
    (void)image_held(app, store->anchor.id, store->anchor.op, "recovered log");
}

/* An image taken by a CAPTURE or a FETCH. One the application already holds
 * stays as durable as it is; a lost or damaged one is replaced. */
static void snapshot_keep(struct iow_app *app, struct vsr_id id, uint64_t op,
                          uint64_t digest)
{
    struct iow_snapshot *s = snapshot_find(app, id);

    for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
        if (app->snapshots[i].used && app->snapshots[i].fault != VSR_IO_OK &&
            id_equal(app->snapshots[i].id, id)) {
            app->snapshots[i].used = false;
        }
    }
    for (uint32_t i = 0; s == NULL && i < IOW_SNAPSHOTS; ++i) {
        if (!app->snapshots[i].used) {
            s = &app->snapshots[i];
            s->captured = s->synced = false;
            s->fault = VSR_IO_OK;
        }
    }
    CHECK(s != NULL);
    s->used = true;
    s->id = id;
    s->op = op;
    s->digest = digest;
}

/* Keeps what the application captured under `id`, which is the world's only
 * one: engines draw them at random. */
static void image_add(struct iow_app *app, struct vsr_id id)
{
    struct iow_image *image;

    iow.images = realloc(iow.images,
                         (iow.images_count + (size_t)1) * sizeof(*iow.images));
    CHECK(iow.images != NULL);
    image = &iow.images[iow.images_count++];
    image->cluster = app->options.core.cluster;
    image->id = id;
    image->bytes = app->application->capture(app->state, &image->size);
    CHECK(image->bytes != NULL);
}

static const struct iow_image *image_find(const struct iow_app *app,
                                          struct vsr_id id)
{
    for (uint32_t i = 0; i < iow.images_count; ++i) {
        if (id_equal(iow.images[i].cluster, app->options.core.cluster) &&
            id_equal(iow.images[i].id, id)) {
            return &iow.images[i];
        }
    }
    CHECK(false);
    return NULL;
}

/* The digest and op a checkpoint's manifest carries. */
static void manifest_read(const struct vsr_checkpoint *checkpoint,
                          uint64_t *digest, uint64_t *op)
{
    unsigned char bytes[16];
    size_t filled = 0;

    CHECK(checkpoint->manifest.size == 16);
    for (uint32_t i = 0; i < checkpoint->manifest.count; ++i) {
        size_t take = checkpoint->manifest.spans[i].size;

        CHECK(filled + take <= sizeof(bytes));
        memcpy(bytes + filled, checkpoint->manifest.spans[i].data, take);
        filled += take;
    }
    CHECK(filled == 16);
    *digest = get64(bytes);
    *op = get64(bytes + 8);
}

/* A checkpoint returned to the core under a fresh lease: the task's fields,
 * with the manifest the caller's (CAPTURE) or the task's own (FETCH). */
static void complete_checkpoint(struct iow_app *app, uint64_t id,
                                const struct vsr_checkpoint *checkpoint,
                                bool manifest, uint64_t digest)
{
    struct iow_lease *slot = lease_take(app);

    slot->checkpoint = *checkpoint;
    if (manifest) {
        put64(slot->bytes, digest);
        put64(slot->bytes + 8, checkpoint->op);
        slot->spans[0].data = slot->bytes;
        slot->spans[0].size = 16;
        slot->checkpoint.manifest.spans = slot->spans;
        slot->checkpoint.manifest.size = 16;
        slot->checkpoint.manifest.count = 1;
    }
    iow_core_event(app, VSR_EVENT_COMPLETE, VSR_IO_OK, id, &slot->checkpoint,
                   slot->id);
}

static void app_capture(struct iow_app *app, const struct vsr_op *op)
{
    const struct vsr_snapshot_task *task = op->data;

    CHECK(task != NULL && task->checkpoint != NULL);
    CHECK(task->checkpoint->id.hi != 0 || task->checkpoint->id.lo != 0);
    app->captures++;
    /* The engine's half of the last CAPTURE failed (vsr-io.h). */
    for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
        if (app->snapshots[i].captured) {
            app->snapshots[i].used = app->snapshots[i].captured = false;
        }
    }
    if (app->capture_status != VSR_IO_OK) {
        complete_op(app, op->id, app->capture_status);
        return;
    }
    /* The core fences APPLY around CAPTURE: the application is at op. */
    CHECK(app->applied_op == task->checkpoint->op);
    snapshot_keep(app, task->checkpoint->id, task->checkpoint->op, app->digest);
    snapshot_find(app, task->checkpoint->id)->captured = true;
    if (app->application != NULL) {
        image_add(app, task->checkpoint->id);
    }
    complete_checkpoint(app, op->id, task->checkpoint, true, app->digest);
}

static struct iow_node *node_of_replica(struct vsr_id cluster, uint64_t replica)
{
    for (uint32_t a = 0; a < iow.authorizations_count; ++a) {
        const struct iow_authorization *auth = &iow.authorizations[a];

        if (id_equal(auth->cluster, cluster) && auth->replica == replica &&
            auth->node >= 1 && auth->node <= iow.nodes) {
            return &iow.node[auth->node - 1];
        }
    }
    return NULL;
}

static void app_fetch(struct iow_app *app, const struct vsr_op *op)
{
    const struct vsr_snapshot_task *task = op->data;
    struct iow_node *source;
    struct iow_stream_request request;
    uint64_t digest = 0;
    uint64_t at = 0;

    CHECK(task != NULL && task->checkpoint != NULL);
    app->fetches++;
    if (app->fetch_status != VSR_IO_OK) {
        complete_op(app, op->id, app->fetch_status);
        return;
    }
    manifest_read(task->checkpoint, &digest, &at);
    CHECK(at == task->checkpoint->op);
    if (!app->fetch_by_stream) {
        app->fetches_ok++;
        snapshot_keep(app, task->checkpoint->id, at, digest);
        complete_checkpoint(app, op->id, task->checkpoint, false, 0);
        return;
    }
    source = node_of_replica(app->options.core.cluster, task->peer);
    CHECK(!app->fetch.active);
    if (source == NULL || source == app->node) {
        complete_op(app, op->id, VSR_IO_RETRY);
        return;
    }
    memset(&request, 0, sizeof(request));
    request.magic = IOW_STREAM_MAGIC;
    request.kind = IOW_STREAM_APPSNAP;
    request.snapshot = task->checkpoint->id;
    request.cluster = app->options.core.cluster;
    request.replica = task->peer;
    app->fetch.active = true;
    app->fetch.op = op->id;
    app->fetch.checkpoint = task->checkpoint;
    app->fetch.digest = digest;
    app->fetch.cookie = (UINT64_C(1) << 63) | cookie_counter++;
    iow_stream_open(app->node, source->index + 1, app->fetch.cookie, &request)
        ->app = app;
}

/* The application's image arrived (or not): FETCH completes OK only with
 * every byte of the image the manifest names. */
static void app_fetch_end(struct iow_app *app, const struct iow_rstream *s)
{
    uint64_t op = app->fetch.op;

    CHECK(app->fetch.active);
    app->fetch.active = false;
    if (s->status == VSR_IO_OK && !s->mismatch &&
        s->received == IOW_APPSNAP_BYTES) {
        app->fetches_ok++;
        snapshot_keep(app, app->fetch.checkpoint->id, app->fetch.checkpoint->op,
                      app->fetch.digest);
        complete_checkpoint(app, op, app->fetch.checkpoint, false, 0);
        return;
    }
    complete_op(app, op, VSR_IO_RETRY);
}

static void app_install(struct iow_app *app, const struct vsr_op *op)
{
    const struct vsr_snapshot_task *task = op->data;
    uint64_t digest = 0;
    uint64_t at = 0;

    CHECK(task != NULL);
    app->installs++;
    const bool opening_image =
        vsr_io_store_image_owns(&app->replica->store, op->id);
    const uint32_t restart = working_restart(app, opening_image ? task : NULL);
    struct iow_history *h = history_number(app->options.core.cluster, restart);
    if (task->checkpoint == NULL) {
        CHECK(task->op == 0);
        app->digest = 0;
        app->applied_op = 0;
        memset(&app->installed, 0, sizeof(app->installed));
        if (app->application != NULL) {
            app->application->reset(app->state);
        }
    } else {
        int32_t fault = image_fault_of(app, task->checkpoint->id);

        if (fault != VSR_IO_OK) {
            app->image_faults++;
            complete_op(app, op->id, fault);
            return;
        }
        manifest_read(task->checkpoint, &digest, &at);
        CHECK(at == task->checkpoint->op);
        history_check(app, h, at, digest, NULL);
        CHECK(image_held(app, task->checkpoint->id, at, "INSTALL")->digest ==
              digest);
        app->digest = digest;
        app->applied_op = at;
        app->installed = task->checkpoint->id;
        if (app->application != NULL) {
            const struct iow_image *image =
                image_find(app, task->checkpoint->id);

            app->application->install(app->state, image->bytes, image->size);
        }
    }
    app->application_restart = h->restart;
    complete_op(app, op->id, VSR_IO_OK);
}

static void app_sync(struct iow_app *app, const struct vsr_op *op)
{
    const struct vsr_snapshot_task *task = op->data;
    struct iow_snapshot *s;

    CHECK(task != NULL && task->checkpoint != NULL);
    app->syncs++;
    app->sync_ns = iow_now();
    s = snapshot_find(app, task->checkpoint->id);
    CHECK(s != NULL);
    s->captured = false;
    s->synced = app->sync_status == VSR_IO_OK;
    complete_op(app, op->id, app->sync_status);
}

static void app_drop(struct iow_app *app, const struct vsr_op *op)
{
    const struct vsr_snapshot_task *task = op->data;

    app->drops++;
    if (task != NULL && task->checkpoint != NULL) {
        struct iow_snapshot *s = snapshot_find(app, task->checkpoint->id);

        if (s != NULL) {
            s->used = false;
        }
    }
    complete_op(app, op->id, VSR_IO_OK);
}

static void app_core_op(struct iow_app *app, const struct vsr_op *op)
{
    const struct vsr_read_fence *fence;
    const struct vsr_reply *reply;

    switch (op->type) {
    case VSR_OP_APPLY: {
        const uint32_t restart = working_restart(app, NULL);
        if (app->hold_apply) {
            CHECK(app->held_apply == 0);
            app->held_apply = op->id;
            app->held_data = op->data;
            history_watch(app)->held_restart = restart;
            return;
        }
        complete_apply(app, op->id, op->data, restart);
        return;
    }
    case VSR_OP_READ_READY:
        fence = op->data;
        app->read_ready++;
        /* The core fences APPLY around READ_READY, as around CAPTURE. */
        CHECK(app->applied_op == fence->applied);
        if (iow.read_ready != NULL) {
            iow.read_ready(app, fence);
        }
        complete_op(app, op->id, VSR_IO_OK);
        return;
    case VSR_OP_REPLY:
        reply = op->data;
        app->replies++;
        app->last_reply_status = reply->status;
        if (reply->status < 16) {
            app->reply_statuses[reply->status]++;
        }
        if (reply->status == VSR_REPLY_OK) {
            app->replies_ok++;
        }
        if ((reply->flags & VSR_REPLY_EXECUTED) != 0) {
            app->replies_executed++;
        }
        reply_check(app, reply);
        if (iow.reply != NULL) {
            iow.reply(app, op->arg, reply);
        }
        complete_op(app, op->id, VSR_IO_OK);
        return;
    case VSR_OP_SNAPSHOT_CAPTURE:
        app_capture(app, op);
        return;
    case VSR_OP_SNAPSHOT_FETCH:
        app_fetch(app, op);
        return;
    case VSR_OP_SNAPSHOT_SYNC:
        app_sync(app, op);
        return;
    case VSR_OP_SNAPSHOT_INSTALL:
        app_install(app, op);
        return;
    case VSR_OP_SNAPSHOT_DROP:
        app_drop(app, op);
        return;
    case VSR_OP_RELEASE:
        lease_release(app, op->arg);
        return;
    default:
        fprintf(stderr, "unexpected forwarded op type %u\n", op->type);
        CHECK(false);
    }
}

/* -------------------------------------------------------------------------
 * Streams
 * ---------------------------------------------------------------------- */

struct iow_stream_request iow_pattern(uint64_t seed, uint64_t length,
                                      uint32_t piece)
{
    struct iow_stream_request r;

    memset(&r, 0, sizeof(r));
    r.magic = IOW_STREAM_MAGIC;
    r.kind = IOW_STREAM_PATTERN;
    r.seed = seed;
    r.length = length;
    r.stop = length;
    r.piece = piece;
    r.write_kind = VSR_IO_WRITE_BUFFERS;
    r.close_status = VSR_IO_OK;
    return r;
}

struct iow_rstream *iow_rstream_find(struct iow_node *n, uint64_t cookie)
{
    for (uint32_t i = 0; i < IOW_STREAMS; ++i) {
        if (n->rstreams[i].used && n->rstreams[i].cookie == cookie) {
            return &n->rstreams[i];
        }
    }
    return NULL;
}

struct iow_sstream *iow_sstream_find(struct iow_node *n, uint64_t handle)
{
    for (uint32_t i = 0; i < IOW_STREAMS; ++i) {
        if (n->sstreams[i].used && n->sstreams[i].handle == handle) {
            return &n->sstreams[i];
        }
    }
    return NULL;
}

struct iow_rstream *iow_stream_open(struct iow_node *n, uint64_t peer,
                                    uint64_t cookie,
                                    const struct iow_stream_request *request)
{
    struct iow_rstream *s = NULL;
    struct vsr_io_event event;

    for (uint32_t i = 0; i < IOW_STREAMS; ++i) {
        if (!n->rstreams[i].used || n->rstreams[i].ended) {
            if (!n->rstreams[i].used || n->rstreams[i].app == NULL) {
                s = &n->rstreams[i];
                break;
            }
        }
    }
    CHECK(s != NULL);
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->cookie = cookie;
    s->seed = request->kind == IOW_STREAM_APPSNAP ? 0 : request->seed;
    s->status = -1;
    s->request = *request;
    s->open.node = peer;
    s->open.request.data = &s->request;
    s->open.request.size = sizeof(s->request);
    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_STREAM_OPEN;
    event.event.id = cookie;
    event.event.data = &s->open;
    event.event.lease = lease_counter++;
    iow_queue(n, &event);
    return s;
}

/* A rail COMPLETE, submitted at once (a rail completion is never AGAIN). */
static void rail_complete(struct iow_node *n, uint64_t id, int32_t status)
{
    struct vsr_io_event event;
    uint32_t consumed = 0;

    memset(&event, 0, sizeof(event));
    event.kind = VSR_IO_EVENT_COMPLETE;
    event.event.type = VSR_EVENT_COMPLETE;
    event.event.id = id;
    event.event.status = status;
    CHECK(PURE(n, vsr_io_submit(n->io, &event, 1, &consumed)) == VSR_OK);
    CHECK(consumed == 1);
}

void iow_release_data(struct iow_node *n)
{
    n->hold_data = false;
    for (uint32_t i = 0; i < n->held_data_count; ++i) {
        rail_complete(n, n->held_data[i], VSR_IO_OK);
    }
    n->held_data_count = 0;
}

/* A record that nobody uses, else that of an application's image served: an
 * ended pattern's stays for the test to look at. */
static struct iow_sstream *sstream_take(struct iow_node *n)
{
    struct iow_sstream *s = NULL;
    unsigned char *buffer;

    for (uint32_t i = 0; i < IOW_STREAMS; ++i) {
        struct iow_sstream *r = &n->sstreams[i];

        if (!r->used) {
            s = r;
            break;
        }
        if (s == NULL && r->ended && r->kind == IOW_STREAM_APPSNAP) {
            s = r;
        }
    }
    CHECK(s != NULL);
    buffer = s->buffer;
    memset(s, 0, sizeof(*s));
    s->buffer = buffer;
    s->used = true;
    return s;
}

/* The source of a harness stream: decides from the request's bytes. */
static void rail_serve(struct iow_node *n, uint64_t op,
                       const struct vsr_io_stream_serve *serve)
{
    struct iow_stream_request r;
    struct iow_sstream *s;

    n->stream_serves++;
    CHECK(serve->request.size == sizeof(r));
    memcpy(&r, serve->request.data, sizeof(r));
    CHECK(r.magic == IOW_STREAM_MAGIC);
    s = sstream_take(n);
    s->handle = serve->stream;
    s->status = -1;
    if (r.kind == IOW_STREAM_APPSNAP) {
        struct iow_app *app = NULL;
        struct iow_snapshot *snap = NULL;

        for (uint32_t i = 0; i < IOW_REPLICAS; ++i) {
            if (n->apps[i].attached &&
                id_equal(n->apps[i].options.core.cluster, r.cluster) &&
                n->apps[i].options.core.replica == r.replica) {
                app = &n->apps[i];
            }
        }
        if (app != NULL) {
            snap = snapshot_find(app, r.snapshot);
        }
        if (snap == NULL) {
            r.refuse = VSR_IO_NOT_FOUND;
        } else {
            r.seed = snap->digest;
            r.length = IOW_APPSNAP_BYTES;
            r.stop = r.length;
            r.piece = 4096;
            r.write_kind = VSR_IO_WRITE_BUFFERS;
            r.close_status = VSR_IO_OK;
        }
    }
    s->kind = r.kind;
    s->seed = r.seed;
    s->length = r.length;
    s->stop = r.stop < r.length ? r.stop : r.length;
    s->piece = r.piece > 0 ? r.piece : 1024;
    s->write_kind = r.write_kind;
    s->close_status = r.close_status;
    s->hold = r.hold != 0;
    if (r.write_kind == VSR_IO_WRITE_BUFFERS) {
        CHECK(s->length <= IOW_STREAM_BYTES);
        for (uint64_t i = 0; i < s->length; ++i) {
            s->buffer[i] = iow_pattern_byte(s->seed, i);
        }
    } else {
        CHECK(s->seed == IOW_FILE_SEED && n->file_ready);
    }
    if (r.refuse != 0) {
        /* A refused stream is freed by the engine without an END op. */
        s->used = false;
        rail_complete(n, op, r.refuse);
        return;
    }
    if (n->hold_serve) {
        s->serve_op = op;
        return;
    }
    s->accepted = true;
    rail_complete(n, op, VSR_IO_OK);
}

/* Sources write what they can: AGAIN (the window) waits for WRITTEN. */
static bool pump_sources(struct iow_node *n)
{
    bool progress = false;

    for (uint32_t i = 0; i < IOW_STREAMS; ++i) {
        struct iow_sstream *s = &n->sstreams[i];

        while (s->used && s->accepted && !s->closed && !s->ended) {
            struct vsr_io_event event;
            uint32_t consumed = 0;
            int rc;

            memset(&event, 0, sizeof(event));
            if (s->queued < s->stop) {
                uint32_t at = s->writes % IOW_STREAM_WRITES;
                struct vsr_io_stream_write *w = &s->descriptors[at];
                uint64_t take = s->stop - s->queued;

                CHECK(s->writes - s->written < IOW_STREAM_WRITES);
                if (take > s->piece) {
                    take = s->piece;
                }
                memset(w, 0, sizeof(*w));
                w->stream = s->handle;
                w->write = s->writes + 1u;
                w->kind = s->write_kind;
                if (s->write_kind == VSR_IO_WRITE_FILE) {
                    w->slot = IOW_CALLER_SLOT;
                    w->offset = s->queued;
                    w->length = take;
                } else {
                    s->spans[at].data = s->buffer + s->queued;
                    s->spans[at].size = (size_t)take;
                    w->buffers.spans = &s->spans[at];
                    w->buffers.size = take;
                    w->buffers.count = 1;
                    event.event.lease = lease_counter++;
                }
                event.kind = VSR_IO_EVENT_STREAM_WRITE;
                event.event.data = w;
                rc = PURE(n, vsr_io_submit(n->io, &event, 1, &consumed));
                if (rc == VSR_AGAIN) {
                    break;
                }
                if (rc != VSR_OK) {
                    /* Ended under the caller before its END op was read. */
                    s->closed = true;
                    break;
                }
                s->queued += take;
                s->writes++;
                progress = true;
                continue;
            }
            if (s->hold) {
                break;
            }
            event.kind = VSR_IO_EVENT_STREAM_CLOSE;
            event.event.id = s->handle;
            event.event.status = s->close_status;
            rc = PURE(n, vsr_io_submit(n->io, &event, 1, &consumed));
            s->closed = true;
            progress = true;
            /* EINVAL: the stream ended first (decisions/stream-early-ends). */
            (void)rc;
        }
    }
    return progress;
}

static void rail_data(struct iow_node *n, uint64_t op,
                      const struct vsr_io_stream_data *data)
{
    struct iow_rstream *s = iow_rstream_find(n, data->stream);
    const unsigned char *bytes = data->bytes.data;

    n->stream_data++;
    CHECK(s != NULL && !s->ended);
    s->data_ops++;
    if (data->offset != s->received) {
        s->mismatch = true;
    }
    if (s->app != NULL && s->seed == 0) {
        s->seed = s->app->fetch.digest;
    }
    for (size_t i = 0; i < data->bytes.size; ++i) {
        if (bytes[i] != iow_pattern_byte(s->seed, data->offset + i)) {
            s->mismatch = true;
            break;
        }
    }
    s->received += data->bytes.size;
    if (n->hold_data) {
        CHECK(n->held_data_count < IOW_PENDING);
        n->held_data[n->held_data_count++] = op;
        return;
    }
    rail_complete(n, op, VSR_IO_OK);
}

static void rail_end(struct iow_node *n, const struct vsr_io_stream_end *end)
{
    struct iow_rstream *r = iow_rstream_find(n, end->stream);
    struct iow_sstream *s = iow_sstream_find(n, end->stream);

    n->stream_ends++;
    if (r != NULL && !r->ended) {
        r->ended = true;
        r->status = end->status;
        r->end_bytes = end->bytes;
        if (r->app != NULL) {
            struct iow_app *app = r->app;

            r->app = NULL;
            if (app->attached && app->fetch.active &&
                app->fetch.cookie == r->cookie) {
                app_fetch_end(app, r);
            }
        }
        return;
    }
    CHECK(s != NULL && !s->ended);
    s->ended = true;
    s->status = end->status;
    s->end_bytes = end->bytes;
}

/* A forwarded op and its rail descriptor, copied before any other engine
 * call can reuse the ring entry the descriptor lives in
 * (decisions/ready-made-loop). */
struct op_copy {
    struct vsr_io_op op;
    union {
        struct vsr_io_stream_serve serve;
        struct vsr_io_stream_data data;
        struct vsr_io_stream_end end;
        struct vsr_io_stream_written written;
        struct vsr_io_link_wanted wanted;
        struct vsr_status status;
    } rail;
};

static void copy_op(struct op_copy *out, const struct vsr_io_op *op)
{
    out->op = *op;
    switch (op->kind) {
    case VSR_IO_OP_STREAM_SERVE:
        out->rail.serve = *(const struct vsr_io_stream_serve *)op->op.data;
        out->op.op.data = &out->rail.serve;
        break;
    case VSR_IO_OP_STREAM_DATA:
        out->rail.data = *(const struct vsr_io_stream_data *)op->op.data;
        out->op.op.data = &out->rail.data;
        break;
    case VSR_IO_OP_STREAM_END:
        out->rail.end = *(const struct vsr_io_stream_end *)op->op.data;
        out->op.op.data = &out->rail.end;
        break;
    case VSR_IO_OP_STREAM_WRITTEN:
        out->rail.written = *(const struct vsr_io_stream_written *)op->op.data;
        out->op.op.data = &out->rail.written;
        break;
    case VSR_IO_OP_LINK_WANTED:
        out->rail.wanted = *(const struct vsr_io_link_wanted *)op->op.data;
        out->op.op.data = &out->rail.wanted;
        break;
    case VSR_IO_OP_STATUS:
        out->rail.status = *(const struct vsr_status *)op->op.data;
        out->op.op.data = &out->rail.status;
        break;
    default:
        break;
    }
}

static void app_op(struct iow_node *n, const struct vsr_io_op *op)
{
    struct iow_app *app;

    switch (op->kind) {
    case VSR_IO_OP_CORE:
        app = app_of(n, op->replica);
        CHECK(app != NULL);
        app_core_op(app, &op->op);
        return;
    case VSR_IO_OP_STATUS:
        app = app_of(n, op->replica);
        CHECK(app != NULL);
        app->status = *(const struct vsr_status *)op->op.data;
        app->statuses++;
        if (app->status.state == VSR_STATE_STOPPED) {
            app->stopped_statuses++;
        }
        if (app->status.failure.code != VSR_FAILURE_NONE &&
            app->failed_ns == 0) {
            app->failed_ns = iow_now();
        }
        return;
    case VSR_IO_OP_STREAM_SERVE:
        rail_serve(n, op->op.id, op->op.data);
        return;
    case VSR_IO_OP_STREAM_DATA:
        rail_data(n, op->op.id, op->op.data);
        return;
    case VSR_IO_OP_STREAM_END:
        rail_end(n, op->op.data);
        return;
    case VSR_IO_OP_STREAM_WRITTEN: {
        const struct vsr_io_stream_written *w = op->op.data;
        struct iow_sstream *s = iow_sstream_find(n, w->stream);

        n->stream_written++;
        CHECK(s != NULL);
        CHECK(w->write == (uint64_t)s->written + 1u);
        s->written++;
        return;
    }
    case VSR_IO_OP_LINK_WANTED:
        n->links_wanted++;
        return;
    case VSR_IO_OP_HANDSHAKE:
    default:
        fprintf(stderr, "unexpected rail op kind %u\n", op->kind);
        CHECK(false);
    }
}

/* -------------------------------------------------------------------------
 * The loop
 * ---------------------------------------------------------------------- */

/* Submits the pending events in order; AGAIN keeps the rest for the next
 * poll, anything else is a harness failure. What the engine still refuses when
 * an iteration ends waits for the next one: only something else that happens
 * on the node can make room for it. */
static void submit_pending(struct iow_node *n)
{
    uint32_t consumed = 0;
    int rc;

    if (n->pending_count == 0) {
        return;
    }
    rc = PURE(n, vsr_io_submit(n->io, n->pending, n->pending_count, &consumed));
    if (rc != VSR_OK && rc != VSR_AGAIN) {
        fprintf(stderr,
                "node %u: submit refused event %u (kind %u type %u): %d\n",
                n->index, consumed, n->pending[consumed].kind,
                n->pending[consumed].event.type, rc);
        CHECK(false);
    }
    memmove(n->pending, n->pending + consumed,
            (size_t)(n->pending_count - consumed) * sizeof(n->pending[0]));
    n->pending_count -= consumed;
}

static void foreign_complete(struct iow_node *n, const struct vsr_io_cqe *cqe)
{
    n->foreign++;
    if (cqe->user_data == n->foreign_user_data) {
        n->foreign_seen = true;
        n->foreign_result = cqe->result;
    }
}

/* vsr-io.h's rule for a refused submission: keep the records not taken,
 * less the PROVIDE records when any was taken (they ran), then wait the
 * engine's backoff with no records, ended early by a completion. */
static void iterate_refused(struct iow_node *n, const struct vsr_io_sqe *sqes,
                            uint32_t count, uint32_t taken, uint64_t now)
{
    uint64_t backoff;

    CHECK(taken <= count);
    n->kept_count = 0;
    for (uint32_t i = taken; i < count; ++i) {
        if (taken > 0 && sqes[i].opcode == VSR_IO_SQE_PROVIDE) {
            continue;
        }
        n->kept[n->kept_count++] = sqes[i];
    }
    n->refusals++;
    backoff = vsr_io_engine_backoff(n->io, n->refusals);
    n->retry_at = now + backoff;
    n->deadline = n->retry_at;
    n->busy = false;
    if (iow.backend == IOW_SIM) {
        CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, NULL, 0, NULL, 1, 0,
                                         n->retry_at) == 0);
    }
}

void iow_iterate(struct iow_node *n)
{
    struct vsr_io_cqe cqes[CQES];
    struct vsr_io_sqe sqes[BATCH];
    struct vsr_io_op ops[OPS_MAX];
    static struct op_copy copies[OPS_MAX];
    uint32_t capacity =
        n->options.limits.ops < OPS_MAX ? n->options.limits.ops : OPS_MAX;
    uint64_t now = n->ex.ops->now(n->ex.ctx);
    uint32_t reaped = n->ex.ops->reap(n->ex.ctx, cqes, CQES);
    uint32_t count = 0;
    uint32_t taken = 0;
    uint64_t deadline = 0;
    uint32_t rounds = 0;
    bool busy = reaped > 0;
    int rc;

    if (iow.trace) {
        fprintf(stderr, "iterate node %u at %" PRIu64 " reaped %u\n", n->index,
                now, reaped);
    }
    for (uint32_t i = 0; i < reaped; ++i) {
        if (VSR_IO_OWNER(cqes[i].user_data) == IOW_OWNER) {
            CHECK(PURE(n, vsr_io_complete(n->io, &cqes[i], 1)) == VSR_OK);
        } else {
            foreign_complete(n, &cqes[i]);
        }
    }
    for (;;) {
        uint32_t k = 0;
        uint32_t flags = 0;
        uint32_t before;
        bool pumped;

        CHECK(PURE(n,
                   vsr_io_poll(n->io, now, ops, n->hold_ops != 0 ? 0 : capacity,
                               &k, &flags)) == VSR_OK);
        for (uint32_t r = 0; r < IOW_REPLICAS; ++r) {
            observe_history(&n->apps[r]);
            recovery_check(&n->apps[r]);
        }
        for (uint32_t i = 0; i < k; ++i) {
            copy_op(&copies[i], &ops[i]);
        }
        for (uint32_t i = 0; i < k; ++i) {
            app_op(n, &copies[i].op);
        }
        before = n->pending_count;
        submit_pending(n);
        pumped = pump_sources(n);
        if (k > 0 || pumped) {
            busy = true;
        }
        if (k == 0 && n->pending_count == before && !pumped &&
            ((flags & VSR_IO_POLL_MORE) == 0 || n->hold_ops != 0)) {
            break;
        }
        /* The engine must not stay runnable forever in one iteration. */
        if (++rounds > 9990) {
            fprintf(stderr,
                    "node %u round %u: ops %u flags %u pending %u -> %u "
                    "pumped %d\n",
                    n->index, rounds, k, flags, before, n->pending_count,
                    pumped);
            for (uint32_t i = 0; i < k; ++i) {
                fprintf(stderr, "  op kind %u type %u id %" PRIx64 "\n",
                        copies[i].op.kind, copies[i].op.op.type,
                        copies[i].op.op.id);
            }
            if (rounds == 9999) {
                iow_dump_node(n);
            }
        }
        CHECK(rounds < 10000);
    }
    if (n->kept_count > 0 && (iow.backend == IOW_SIM || now >= n->retry_at)) {
        /* A refused submission's records go out first and alone, with no
         * prepare until they are taken (vsr-io.h's loop). */
        memcpy(sqes, n->kept, (size_t)n->kept_count * sizeof(sqes[0]));
        count = n->kept_count;
        deadline = now;
    } else if (n->kept_count > 0) {
        /* Rings: the backoff is the idle wait's. */
        deadline = n->retry_at;
    } else {
        CHECK(PURE(n, vsr_io_prepare(n->io, now, sqes, BATCH, &count,
                                     &deadline)) == VSR_OK);
    }
    if (count > 0) {
        busy = true;
    }
    if (iow.trace) {
        fprintf(stderr, "  node %u prepared %u deadline %" PRIu64 "\n",
                n->index, count, deadline);
    }
    /* An iteration that did nothing and asks to run again at once (its
     * deadline already past) is a busy loop in the code under test when it
     * repeats: a real loop would spin at full CPU. */
    if (!busy && deadline <= now) {
        if (++n->spins >= 1000) {
            fprintf(stderr,
                    "node %u spins: nothing to do, deadline %" PRIu64
                    " at %" PRIu64 "\n",
                    n->index, deadline, now);
            iow_dump_node(n);
            CHECK(false);
        }
    } else {
        n->spins = 0;
    }
    n->deadline = deadline;
    n->busy = busy;
    if (iow.backend == IOW_SIM) {
        rc = n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, &taken, 1, 0,
                                        deadline);
    } else {
        rc =
            n->ex.ops->submit_and_wait(n->ex.ctx, sqes, count, &taken, 0, 0, 0);
    }
    if (rc == 0) {
        n->kept_count = 0;
        n->refusals = 0;
        return;
    }
    if (vsr_io_errno_class(rc) == VSR_IO_ERRNO_PROGRAMMING) {
        fprintf(stderr, "node %u: submit_and_wait %d\n", n->index, rc);
        CHECK(false);
    }
    iterate_refused(n, sqes, count, taken, now);
}

static bool node_ready(const struct iow_node *n)
{
    if (!n->open) {
        return false;
    }
    if ((!n->hook.holding || n->hook.reverse) && n->hook.held_count > 0) {
        return true;
    }
    if (n->faulty != NULL && n->faulty->held_count > 0) {
        return true;
    }
    return vsr_sim_ready(iow.sim, n->index) != 0;
}

/* Rings: nothing moved in a round, so wait for a completion on any ring
 * or the earliest deadline, at most a millisecond. */
static void uring_idle(void)
{
    struct pollfd fds[IOW_NODES];
    uint32_t count = 0;
    uint64_t now = monotonic();
    uint64_t wait = IOW_MS;

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        const struct iow_node *n = &iow.node[i];

        if (!n->open) {
            continue;
        }
        if (n->busy || (n->faulty != NULL && n->faulty->held_count > 0) ||
            ((!n->hook.holding || n->hook.reverse) && n->hook.held_count > 0)) {
            return;
        }
        if (n->deadline <= now) {
            return;
        }
        if (n->deadline - now < wait) {
            wait = n->deadline - now;
        }
        fds[count].fd = vsr_io_uring_fd(&n->base);
        fds[count].events = POLLIN;
        fds[count].revents = 0;
        count++;
    }
    {
        struct timespec ts;

        ts.tv_sec = 0;
        ts.tv_nsec = (long)wait;
        (void)ppoll(fds, count, &ts, NULL);
    }
}

bool iow_round(void)
{
    bool ran = false;

    iow.rounds++;
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];

        if (iow.backend == IOW_SIM ? node_ready(n) : n->open) {
            iow_iterate(n);
            ran = true;
            if (iow.iterated != NULL) {
                iow.iterated(n);
            }
        }
        if (iow.watch.halted) {
            return true;
        }
    }
    if (iow.backend == IOW_SIM) {
        /* vsr_sim_advance moves the clock whenever no event is due, even
         * past a node that became ready during its own iteration (a record
         * completing at submission): run those first. A node ready only
         * because the deadline it asked for has passed, after an iteration
         * that did nothing, is a loop that would spin while real time
         * passes: the clock moves (the spin counter watches it). */
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            const struct iow_node *n = &iow.node[i];

            if (node_ready(n) && (n->busy || n->spins == 0)) {
                return true;
            }
        }
        return vsr_sim_advance(iow.sim) >= 0 || ran;
    }
    uring_idle();
    return true;
}

/* The simulation moves its clock to the next pending event, which may lie
 * far beyond the stretch a test asked for: a caller TIMEOUT record on the
 * first open node stops the clock at the stretch's end. */
static void sim_stop_at(uint64_t ns)
{
    static uint64_t counter = 1;

    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];
        struct vsr_io_sqe sqe;

        if (!n->open) {
            continue;
        }
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = VSR_IO_SQE_TIMEOUT;
        sqe.fd = -1;
        sqe.offset = ns;
        sqe.user_data =
            VSR_IO_USER_DATA(IOW_APP_OWNER, (UINT64_C(0x71) << 40) | counter++);
        CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, &sqe, 1, NULL, 0, 0, 0) ==
              0);
        return;
    }
}

bool iow_run_until(iow_predicate until, void *ctx, uint64_t ns)
{
    uint64_t end = iow_now() + ns;

    if (iow.backend == IOW_SIM) {
        sim_stop_at(ns);
    }
    for (uint64_t round = 0; round < UINT64_C(20000000); ++round) {
        bool alive;

        if (until(ctx)) {
            return true;
        }
        alive = iow_round();
        if (until(ctx)) {
            return true;
        }
        if (iow_now() >= end || !alive || iow.watch.halted) {
            return until(ctx);
        }
    }
    CHECK(false);
    return false;
}

void iow_run_for(uint64_t ns)
{
    uint64_t end = iow_now() + ns;

    if (iow.backend == IOW_SIM) {
        sim_stop_at(ns);
    }
    for (uint64_t round = 0; round < UINT64_C(20000000); ++round) {
        if (iow_now() >= end || iow.watch.halted || !iow_round()) {
            return;
        }
    }
    CHECK(false);
}

/* -------------------------------------------------------------------------
 * The caller's own records: directories and the pattern file
 * ---------------------------------------------------------------------- */

/* One record of the caller's through the node's executor, completions of
 * the engine's reaped meanwhile going to the engine (it only queues). */
static int32_t caller_record(struct iow_node *n, struct vsr_io_sqe *sqe)
{
    static uint64_t counter = 1;

    sqe->user_data = VSR_IO_USER_DATA(IOW_APP_OWNER, counter++);
    n->foreign_user_data = sqe->user_data;
    n->foreign_seen = false;
    CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, sqe, 1, NULL, 0, 0, 0) == 0);
    for (uint32_t i = 0; i < 1000000 && !n->foreign_seen; ++i) {
        struct vsr_io_cqe cqes[CQES];
        uint32_t reaped = n->ex.ops->reap(n->ex.ctx, cqes, CQES);

        for (uint32_t j = 0; j < reaped; ++j) {
            if (VSR_IO_OWNER(cqes[j].user_data) == IOW_OWNER) {
                CHECK(PURE(n, vsr_io_complete(n->io, &cqes[j], 1)) == VSR_OK);
            } else {
                foreign_complete(n, &cqes[j]);
            }
        }
        if (n->foreign_seen) {
            break;
        }
        if (iow.backend == IOW_SIM) {
            (void)vsr_sim_advance(iow.sim);
        } else {
            CHECK(n->ex.ops->submit_and_wait(n->ex.ctx, NULL, 0, NULL, 1, 0,
                                             monotonic() + IOW_MS) == 0);
        }
    }
    CHECK(n->foreign_seen);
    return n->foreign_result;
}

void iow_make_directory(struct iow_node *n, const char *path)
{
    if (iow.backend == IOW_URING) {
        CHECK(mkdir(path, 0755) == 0 || errno == EEXIST);
        return;
    }
    {
        struct vsr_io_sqe sqe;
        int32_t rc;

        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = VSR_IO_SQE_MKDIRAT;
        sqe.fd = VSR_SIM_ROOT;
        sqe.addr = path;
        sqe.length = 0755;
        rc = caller_record(n, &sqe);
        CHECK(rc == 0 || rc == -EEXIST);
    }
}

/* Opens `path` at IOW_ROOT_SLOT. */
static void caller_open(struct iow_node *n, const char *path, uint32_t flags)
{
    struct vsr_io_sqe sqe;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_OPENAT;
    sqe.flags = VSR_IO_SQE_DIRECT;
    sqe.fd = VSR_SIM_ROOT;
    sqe.fd2 = (int32_t)IOW_ROOT_SLOT;
    sqe.addr = path;
    sqe.op_flags = flags;
    sqe.length = (flags & O_CREAT) != 0 ? 0644 : 0;
    CHECK(caller_record(n, &sqe) == (int32_t)IOW_ROOT_SLOT);
}

/* FSYNCs and closes what caller_open opened. */
static void caller_sync_close(struct iow_node *n)
{
    struct vsr_io_sqe sqe;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_FSYNC;
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.fd = (int32_t)IOW_ROOT_SLOT;
    CHECK(caller_record(n, &sqe) == 0);
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_CLOSE;
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.fd = (int32_t)IOW_ROOT_SLOT;
    CHECK(caller_record(n, &sqe) == 0);
}

void iow_sync_root(struct iow_node *n)
{
    CHECK(iow.backend == IOW_SIM);
    caller_open(n, ".", O_RDONLY | O_DIRECTORY);
    caller_sync_close(n);
}

void iow_make_file(struct iow_node *n, const char *directory, const char *name,
                   const void *bytes, uint32_t size)
{
    struct vsr_io_sqe sqe;
    char path[512];
    int written = snprintf(path, sizeof(path), "%s/%s", directory, name);

    CHECK(iow.backend == IOW_SIM);
    CHECK(written > 0 && (size_t)written < sizeof(path));
    caller_open(n, path, O_RDWR | O_CREAT | O_EXCL);
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_WRITE;
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.fd = (int32_t)IOW_ROOT_SLOT;
    sqe.addr = bytes;
    sqe.length = size;
    CHECK(caller_record(n, &sqe) == (int32_t)size);
    caller_sync_close(n);
    caller_open(n, directory, O_RDONLY | O_DIRECTORY);
    caller_sync_close(n);
}

void iow_unlink(struct iow_node *n, const char *path)
{
    struct vsr_io_sqe sqe;

    CHECK(iow.backend == IOW_SIM);
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_UNLINKAT;
    sqe.fd = VSR_SIM_ROOT;
    sqe.addr = path;
    CHECK(caller_record(n, &sqe) == 0);
}

void iow_caller_file(struct iow_node *n)
{
    struct vsr_io_sqe sqe;
    char path[300];
    int written;

    if (n->file_ready) {
        return;
    }
    if (iow.backend == IOW_URING) {
        written = snprintf(path, sizeof(path), "%s/n%u-file", iow.directory,
                           n->index);
    } else {
        written = snprintf(path, sizeof(path), "caller-file");
    }
    CHECK(written > 0 && (size_t)written < sizeof(path));
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_OPENAT;
    sqe.flags = VSR_IO_SQE_DIRECT;
    sqe.fd = AT_FDCWD; /* VSR_SIM_ROOT in a simulation: the same value. */
    sqe.fd2 = (int32_t)IOW_CALLER_SLOT;
    sqe.addr = path;
    sqe.op_flags = O_RDWR | O_CREAT;
    sqe.length = 0644;
    CHECK(caller_record(n, &sqe) == (int32_t)IOW_CALLER_SLOT);
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = VSR_IO_SQE_WRITE;
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.fd = (int32_t)IOW_CALLER_SLOT;
    sqe.addr = file_bytes;
    sqe.length = IOW_FILE_BYTES;
    CHECK(caller_record(n, &sqe) == (int32_t)IOW_FILE_BYTES);
    n->file_ready = true;
}

/* -------------------------------------------------------------------------
 * Replicas
 * ---------------------------------------------------------------------- */

void iow_replica_options(struct iow_app *app, struct vsr_id cluster,
                         uint64_t replica, uint32_t members, uint32_t mode,
                         uint32_t generation)
{
    struct vsr_options *core = &app->options.core;
    char suffix[16] = "";
    int written;

    memset(&app->options, 0, sizeof(app->options));
    app->seed = membership_first(app->members, 0, members);
    core->cluster = cluster;
    core->incarnation.hi = 0x1Cu;
    core->incarnation.lo = iow.incarnation++;
    core->replica = replica;
    core->seed = &app->seed;
    core->limits = iow.limits;
    core->heartbeat_ns = iow.heartbeat_ns;
    core->view_timeout_ns = iow.view_timeout_ns;
    core->retry_ns = iow.retry_ns;
    core->transfer_timeout_ns = iow.transfer_timeout_ns;
    core->checkpoint_interval = iow.checkpoint_interval;
    core->start_mode = mode;
    core->durability = iow.durability;
    core->join_role = mode == VSR_START_JOIN ? VSR_MEMBER_FULL : 0;
    store_resize();
    app->options.store = iow.store;
    if (generation > 0) {
        written = snprintf(suffix, sizeof(suffix), "-%u", generation);
        CHECK(written > 0 && (size_t)written < sizeof(suffix));
    }
    if (iow.backend == IOW_URING) {
        written = snprintf(app->path, sizeof(app->path),
                           "%s/n%u-c%" PRIu64 "-r%" PRIu64 "%s", iow.directory,
                           app->node->index, cluster.lo, replica, suffix);
    } else {
        written = snprintf(app->path, sizeof(app->path),
                           "c%" PRIu64 "-r%" PRIu64 "%s", cluster.lo, replica,
                           suffix);
    }
    CHECK(written > 0 && (size_t)written < sizeof(app->path));
    app->options.path = app->path;
}

void iow_replica_seed(struct iow_app *app, const struct vsr_membership *seed)
{
    membership_copy(&app->seed, app->members, seed);
}

struct iow_app *iow_attach_with(struct iow_node *n, uint32_t r)
{
    struct iow_app *app = &n->apps[r];
    struct vsr_io_replica_layout layout;
    struct vsr_io_region metadata;
    struct vsr_io_region tail;
    int rc;

    CHECK(n->open && !app->attached);
    memset(app->leases, 0, sizeof(app->leases));
    app->statuses = app->stopped_statuses = 0;
    memset(&app->status, 0, sizeof(app->status));
    app->replies = app->replies_ok = app->replies_executed = 0;
    memset(app->reply_statuses, 0, sizeof(app->reply_statuses));
    app->applies = app->applied_entries = app->releases = 0;
    app->captures = app->fetches = app->fetches_ok = app->installs = 0;
    app->image_faults = 0;
    app->syncs = app->drops = app->read_ready = 0;
    app->sync_ns = app->failed_ns = 0;
    memset(&app->installed, 0, sizeof(app->installed));
    app->recovered = false;
    app->recovered_sequence = app->recovered_checkpoint_op = 0;
    memset(&app->recovered_checkpoint, 0, sizeof(app->recovered_checkpoint));
    app->hold_apply = false;
    app->held_apply = 0;
    app->digest = 0;
    app->applied_op = 0;
    app->application_restart = 0;
    *history_watch(app) = (struct iow_history_watch){0};
    app->commands = 0;
    app->check_history = true;
    /* A crash left a state at genesis. */
    if (app->application != iow.application) {
        state_drop(app);
        app->application = iow.application;
        if (app->application != NULL) {
            app->state = app->application->create();
            CHECK(app->state != NULL);
        }
    }
    memset(&app->fetch, 0, sizeof(app->fetch));
    if (app->options.core.start_mode != VSR_START_RECOVER) {
        iow_make_directory(n, app->path);
    }
    CHECK(vsr_io_replica_layout(n->io, &app->options, &layout) == VSR_OK);
    CHECK(layout.metadata.size <= REPLICA_BYTES);
    CHECK(layout.metadata.alignment <= 4096);
    CHECK(layout.tail.size <= TAIL_BYTES && layout.tail.alignment <= 4096);
    metadata.base = bank(BANK_REPLICA, n->index, n->bank, r);
    metadata.size = REPLICA_BYTES;
    tail.base = bank(BANK_TAIL, n->index, n->bank, r);
    tail.size = layout.tail.size;
    rc = vsr_io_attach(n->io, &app->options, &metadata, &tail, &app->replica);
    if (rc != VSR_OK) {
        fprintf(stderr, "attach: %d\n", rc);
        CHECK(false);
    }
    CHECK(app->replica != NULL);
    app->attached = true;
    /* Attached from outside the loop: the caller's loop runs again. */
    vsr_io_wake(n->io);
    return app;
}

struct iow_app *iow_attach(struct iow_node *n, uint32_t r,
                           struct vsr_id cluster, uint64_t replica,
                           uint32_t members, uint32_t mode)
{
    struct iow_app *app = &n->apps[r];

    app->node = n;
    app->index = r;
    if (app->next_route == 0) {
        app->next_route = 1;
    }
    iow_replica_options(app, cluster, replica, members, mode, 0);
    return iow_attach_with(n, r);
}

bool iow_app_normal(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->attached && app->statuses > 0 &&
           app->status.state == VSR_STATE_NORMAL;
}

bool iow_app_stopped(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_status core;

    if (!app->attached) {
        return false;
    }
    vsr_io_replica_status(app->replica, &core, NULL);
    return app->stopped_statuses > 0 && core.state == VSR_STATE_STOPPED;
}

void iow_stop(struct iow_app *app)
{
    iow_core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
    if (!iow_run_until(iow_app_stopped, app, 20000 * IOW_MS)) {
        iow_dump_node(app->node);
        CHECK(false);
    }
}

void iow_complete_held_apply(struct iow_app *app)
{
    uint64_t id = app->held_apply;

    CHECK(id != 0 && app->held_data != NULL);
    app->held_apply = 0;
    complete_apply(app, id, app->held_data, history_watch(app)->held_restart);
    app->held_data = NULL;
}

static bool detached(void *ctx)
{
    struct iow_app *app = ctx;

    if (vsr_io_detach(app->replica) != VSR_OK) {
        return false;
    }
    /* The detach queued slot clears for the next prepare. */
    vsr_io_wake(app->node->io);
    return true;
}

void iow_detach(struct iow_app *app)
{
    if (!iow_run_until(detached, app, 20000 * IOW_MS)) {
        iow_dump_node(app->node);
        CHECK(false);
    }
    app->attached = false;
    CHECK(iow_leases_out(app) == 0);
    CHECK(vsr_deinit(vsr_io_replica_core(app->replica)) == VSR_OK);
    state_drop(app);
}

/* -------------------------------------------------------------------------
 * Groups
 * ---------------------------------------------------------------------- */

bool iow_group_normal(void *ctx)
{
    const struct iow_group *g = ctx;
    uint64_t view = 0;
    uint64_t epoch = 0;
    bool first = true;

    for (uint32_t i = 0; i < g->count; ++i) {
        const struct iow_app *app = g->apps[i];

        if (app == NULL || !app->attached) {
            continue;
        }
        if (app->statuses == 0 || app->status.state != VSR_STATE_NORMAL ||
            app->status.primary == 0) {
            return false;
        }
        if (!first &&
            (app->status.view != view || app->status.epoch != epoch)) {
            return false;
        }
        view = app->status.view;
        epoch = app->status.epoch;
        first = false;
    }
    return true;
}

struct iow_app *iow_group_primary(const struct iow_group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        const struct iow_app *app = g->apps[i];

        if (app != NULL && app->attached &&
            app->status.primary == app->options.core.replica &&
            app->status.state == VSR_STATE_NORMAL) {
            return g->apps[i];
        }
    }
    return NULL;
}

struct iow_group iow_group_open(uint32_t count, struct vsr_id cluster)
{
    struct iow_group g;

    memset(&g, 0, sizeof(g));
    for (uint32_t i = 0; i < count; ++i) {
        iow_node_open(i);
    }
    iow_mesh(count, cluster);
    g.count = count;
    for (uint32_t i = 0; i < count; ++i) {
        g.apps[i] =
            iow_attach(&iow.node[i], 0, cluster, i + 1, count, VSR_START_NEW);
    }
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    return g;
}

void iow_group_close(struct iow_group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL && g->apps[i]->attached) {
            iow_core_event(g->apps[i], VSR_EVENT_STOP, 0, 0, NULL, 0);
        }
    }
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL && g->apps[i]->attached) {
            if (!iow_run_until(iow_app_stopped, g->apps[i], 20000 * IOW_MS)) {
                iow_dump_node(g->apps[i]->node);
                CHECK(false);
            }
        }
    }
    for (uint32_t i = 0; i < g->count; ++i) {
        if (g->apps[i] != NULL && g->apps[i]->attached) {
            iow_detach(g->apps[i]);
        }
    }
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        if (iow.node[i].open) {
            iow_close_io(&iow.node[i]);
        }
    }
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        struct iow_node *n = &iow.node[i];

        if (!n->open) {
            continue;
        }
        if (!iow_run_until(iow_node_closed, n, 20000 * IOW_MS)) {
            iow_dump_node(n);
            CHECK(false);
        }
        CHECK(vsr_io_deinit(n->io) == VSR_OK);
        n->open = false;
        if (iow.backend == IOW_URING) {
            ring_close(n);
        }
    }
}

struct reply_wait {
    struct iow_app *app;
    uint64_t replies;
};

static bool replies_reached(void *ctx)
{
    const struct reply_wait *want = ctx;

    return !want->app->attached || want->app->replies >= want->replies;
}

void iow_group_commit(struct iow_group *g, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t client = 1 + i % 4;
        uint64_t number = ++client_numbers[client];
        bool done = false;

        for (uint32_t attempt = 0; attempt < 100 && !done; ++attempt) {
            struct iow_app *primary;
            struct reply_wait want;

            if (!iow_run_until(iow_group_normal, g, 20000 * IOW_MS)) {
                for (uint32_t k = 0; k < iow.nodes; ++k) {
                    if (iow.node[k].open) {
                        iow_dump_node(&iow.node[k]);
                    }
                }
                CHECK(false);
            }
            primary = iow_group_primary(g);
            if (primary == NULL) {
                iow_run_for(10 * IOW_MS);
                continue;
            }
            want.app = primary;
            want.replies = primary->replies + 1;
            (void)iow_request(primary, client, number);
            if (!iow_run_until(replies_reached, &want, 5000 * IOW_MS)) {
                continue;
            }
            done =
                primary->attached && primary->last_reply_status == VSR_REPLY_OK;
        }
        if (!done) {
            fprintf(stderr,
                    "no OK reply for client %" PRIu64 " number %" PRIu64 "\n",
                    client, number);
            for (uint32_t k = 0; k < iow.nodes; ++k) {
                if (iow.node[k].open) {
                    iow_dump_node(&iow.node[k]);
                }
            }
            CHECK(false);
        }
    }
}

uint64_t iow_last_number(uint64_t client)
{
    CHECK(client < 64);
    return client_numbers[client];
}

bool iow_group_applied(const struct iow_group *g, uint64_t op)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        const struct iow_app *app = g->apps[i];

        if (app != NULL && app->attached && app->applied_op < op) {
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Checks and dumps
 * ---------------------------------------------------------------------- */

const struct iow_history *iow_history(struct vsr_id cluster, uint32_t restart)
{
    const struct iow_histories *h = histories_find(cluster);
    return h == NULL ? NULL : history_find(h, restart);
}

bool iow_history_at(struct vsr_id cluster, uint32_t restart, uint64_t op,
                    uint64_t *digest)
{
    const struct iow_history *h = iow_history(cluster, restart);
    if (h == NULL || op >= IOW_HISTORY || !h->known[op])
        return false;
    *digest = h->digest[op];
    return true;
}

static uint64_t history_answers(const struct iow_histories *cluster,
                                const struct iow_history *h)
{
    uint64_t last[64] = {0};
    uint64_t end = 0;

    for (uint64_t op = 1; op < IOW_HISTORY; ++op) {
        uint64_t client = h->client[op];
        if (h->request_known[op] && client != 0) {
            CHECK(client < 64);
            CHECK(h->number[op] > last[client]);
            last[client] = h->number[op];
        }
    }
    for (uint32_t i = 0; i < iow.replies_count; ++i) {
        const struct iow_reply_record *r = &iow.replies[i];
        if (!id_equal(r->cluster, cluster->cluster) ||
            r->op > history_prefix(&cluster->lineage, h->restart, r->restart))
            continue;
        CHECK(r->op < IOW_HISTORY && h->known[r->op] &&
              h->request_known[r->op]);
        CHECK(h->client[r->op] == r->client.lo);
        CHECK(h->number[r->op] == r->number);
        end = r->op > end ? r->op : end;
    }
    return end;
}

void iow_check_answers(const struct iow_group *g)
{
    for (uint32_t i = 0; i < g->count; ++i) {
        const struct iow_app *app = g->apps[i];
        if (app == NULL || !app->attached)
            continue;
        struct vsr_status status;
        vsr_io_replica_status(app->replica, &status, NULL);
        const struct iow_history *h =
            history_number(app->options.core.cluster, status.restart);
        const struct iow_histories *cluster =
            histories_find(app->options.core.cluster);
        CHECK(app->applied_op >= history_answers(cluster, h));
        CHECK(app->applied_op < IOW_HISTORY);
        CHECK(app->applied_op == 0 ||
              (h->known[app->applied_op] &&
               h->digest[app->applied_op] == app->digest));
    }
}

void iow_check_idle_replica(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    CHECK(core.outstanding_ops == 0);
    CHECK(core.outstanding_leases == 0);
}

void iow_dump_node(const struct iow_node *n)
{
    struct vsr_io_stats stats;

    if (n->io == NULL) {
        fprintf(stderr, "node %u: no engine\n", n->index);
        return;
    }
    vsr_io_get_stats(n->io, &stats);
    fprintf(stderr,
            "node %u: open %d replicas %u links %u pending %u streams %u "
            "slabs_free %u closed %u failure %d pending events %u\n",
            n->index, n->open, stats.replicas, stats.links, stats.links_pending,
            stats.streams, stats.slabs_free, stats.closed, stats.failure,
            n->pending_count);
    fprintf(stderr, "  hook: rule hits %u held %u marks %u\n", iow_rule_hits(n),
            n->hook.held_count, n->hook.marks_count);
    for (uint32_t j = 0; j < iow.nodes; ++j) {
        struct vsr_io_node_status st;

        if (j != n->index && vsr_io_node_status(n->io, j + 1, &st) == VSR_OK) {
            fprintf(
                stderr,
                "  peer node %u: state %u links %u error %d next dial %" PRIu64
                "\n",
                j + 1, st.state, st.links, st.last_error, st.next_dial_ns);
        }
    }
    fprintf(stderr,
            "  engine: file slots next %u free %u of %u; slots free %u/%u; "
            "forwarded %u\n",
            n->io->file_slot_next, n->io->file_slots_free_count,
            n->io->options.limits.file_slots, n->io->slots.free_count,
            n->io->slots.count, n->io->forwarded_count);
    {
        const struct vsr_io *io = n->io;

        fprintf(stderr, "  engine: clears %u; listener slots",
                io->clears_count);
        for (uint32_t i = 0; i < io->options.listen_count; ++i) {
            fprintf(stderr, " state %u", io->links.listener_table[i].state);
        }
        fprintf(stderr, "\n");
        for (uint32_t i = 0; i < io->links.links_count; ++i) {
            const struct vsr_io_link *link = &io->links.links[i];

            if (link->state != VSR_IO_LINK_FREE) {
                fprintf(stderr,
                        "  link %u: state %u stage %u node %" PRIu64
                        " fd %d raw %d install %u\n",
                        i, link->state, link->stage, link->node, link->fd,
                        link->raw_fd, link->install_slot);
            }
        }
        for (uint32_t r = 0; r < io->options.limits.replicas; ++r) {
            const struct vsr_io_replica *rep = &io->replicas[r];

            if (rep->state == VSR_IO_REPLICA_FREE) {
                continue;
            }
            fprintf(stderr, "  replica %u: log slot %u dir slot %u serves", r,
                    rep->store.file_slot, rep->store.dir_slot);
            for (uint32_t i = 0; i < io->options.limits.streams; ++i) {
                fprintf(stderr, " %u/%u", rep->snapshots.serves[i].state,
                        rep->snapshots.serves[i].slot);
            }
            fprintf(stderr, "\n");
        }
    }
    for (uint32_t r = 0; r < IOW_REPLICAS; ++r) {
        const struct iow_app *app = &n->apps[r];
        struct vsr_status core;
        struct vsr_io_store_status store;

        if (!app->attached) {
            continue;
        }
        vsr_io_replica_status(app->replica, &core, &store);
        {
            const struct vsr_io_replica *rep = app->replica;
            const struct vsr_io_snapshots *s = &rep->snapshots;

            fprintf(
                stderr,
                "  engine replica %u: state %u completions %u deferred %u "
                "priority %u events %u messages %u leases free %u/%u "
                "status statuses %u stopped %u replies %" PRIu64
                " last %u app status primary %" PRIu64 " view %" PRIu64 "\n",
                rep->index, rep->state, rep->completions_count,
                rep->deferred_count, rep->priority_count, rep->events_count,
                rep->messages_count, rep->leases_free, rep->regions_count,
                app->statuses, app->stopped_statuses, app->replies,
                app->last_reply_status, app->status.primary, app->status.view);
            for (uint32_t e = 0; e < s->count; ++e) {
                const struct vsr_io_snapshot *entry = &s->entries[e];

                if (entry->state == 0) {
                    continue;
                }
                fprintf(stderr,
                        "    snapshot %u: state %u op %" PRIu64
                        " type %u fwd %" PRIu64 " caller %d library %d slot %d "
                        "job %u step %u readers %u\n",
                        e, entry->state, entry->op, entry->op_type,
                        entry->forwarded, entry->caller_status,
                        entry->library_status, entry->file_slot, entry->job,
                        entry->step, entry->readers);
            }
        }
        {
            const struct vsr *v = app->replica->core;

            for (uint32_t i = 0; i < v->options.limits.operations; ++i) {
                const struct vsr_operation *op = &v->operations[i];

                if (op->state != 0) {
                    fprintf(stderr,
                            "    core op %u: state %u type %u id %" PRIu64
                            " arg %" PRIu64 " tag %" PRIu64 "\n",
                            i, op->state, op->output.type, op->output.id,
                            op->output.arg, op->tag);
                }
            }
        }
        fprintf(stderr,
                "  replica %" PRIu64 ": state %u view %" PRIu64
                " primary %" PRIu64 " committed %" PRIu64 " applied %" PRIu64
                " checkpoint %" PRIu64
                " ops %u leases %u failure %u/%d op %" PRIu64
                " type %u store readable %" PRIu64 " written %" PRIu64
                " durable %" PRIu64 " error %d waiting %d room %" PRIu64 "\n",
                app->options.core.replica, core.state, core.view, core.primary,
                core.committed, core.applied, core.checkpoint_op,
                core.outstanding_ops, core.outstanding_leases,
                core.failure.code, core.failure.status, core.failure.operation,
                core.failure.operation_type, store.readable, store.written,
                store.durable, store.error, store.waiting, store.room);
    }
}
