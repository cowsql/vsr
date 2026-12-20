/* The caller-ring contract (docs/design/io/uring.md): the test owns the
 * kernel queues. An adopted socket becomes linked only after routing the
 * engine's CQE, and a byte from the peer goes through buffer-selected receive.
 * Native eventfd reads use the same queues but never go through the engine. */
#define _GNU_SOURCE
#include "config.h"

#include "vsr-io.h"

#include "checked.h"
#include "lib/check.h"

#include <errno.h>
#include <linux/io_uring.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* Stable UAPI bits, also when building with pre-6.12 system headers. */
#ifndef IORING_SETUP_NO_SQARRAY
#define IORING_SETUP_NO_SQARRAY (1U << 16)
#endif
#ifndef IORING_FEAT_MIN_TIMEOUT
#define IORING_FEAT_MIN_TIMEOUT (1U << 15)
#endif

#define SECOND UINT64_C(1000000000)

enum {
    SQ_ENTRIES = 16,
    BATCH = 8,
    FILE_SLOTS = 4,
    BUFFER_REGIONS = 2,
    ENGINE_OWNER = 0x31,
    APP_OWNER = 0x72,
    PEER = 2,
};

struct ring {
    int fd;
    struct io_uring_params params;
    unsigned char *queues;
    size_t queues_size;
    struct io_uring_sqe *sqes;
    size_t sqes_size;
    struct io_uring_cqe *cqes;
    _Atomic uint32_t *sq_head;
    _Atomic uint32_t *sq_tail;
    _Atomic uint32_t *cq_head;
    _Atomic uint32_t *cq_tail;
};

struct app_read {
    int fd;
    uint64_t expected;
    uint64_t value;
    bool done;
};

static int ring_open(struct ring *r)
{
    /* MIN_TIMEOUT dates from the same kernel as incremental buffer rings,
     * which the engine uses. This fixture doesn't need MIN_TIMEOUT itself. */
    const uint32_t features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_EXT_ARG |
                              IORING_FEAT_CQE_SKIP | IORING_FEAT_MIN_TIMEOUT;
    struct io_uring_params *p = &r->params;
    struct io_uring_rsrc_register table = {
        .nr = FILE_SLOTS,
        .flags = IORING_RSRC_REGISTER_SPARSE,
    };
    size_t cqes_size;
    long fd;

    p->flags = IORING_SETUP_SUBMIT_ALL | IORING_SETUP_NO_SQARRAY;
    fd = syscall(SYS_io_uring_setup, SQ_ENTRIES, p);
    if (fd < 0) {
        int error = errno;

        if (error == EINVAL) {
            /* An old kernel may refuse the setup flags. Don't hide bad
             * setup on a kernel that otherwise has the required features. */
            struct io_uring_params plain = {0};
            long probe = syscall(SYS_io_uring_setup, 1, &plain);

            if (probe >= 0) {
                CHECK(close((int)probe) == 0);
                if ((plain.features & features) != features) {
                    return -ENOSYS;
                }
            }
        }
        return -error;
    }
    r->fd = (int)fd;
    if ((p->features & features) != features) {
        CHECK(close(r->fd) == 0);
        return -ENOSYS;
    }

    CHECK(vsr_size_mul(p->sq_entries, sizeof(*r->sqes), &r->sqes_size));
    CHECK(vsr_size_mul(p->cq_entries, sizeof(*r->cqes), &cqes_size));
    CHECK(vsr_size_add(p->cq_off.cqes, cqes_size, &r->queues_size));
    r->queues = mmap(NULL, r->queues_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     r->fd, IORING_OFF_SQ_RING);
    CHECK(r->queues != MAP_FAILED);
    r->sqes = mmap(NULL, r->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   r->fd, IORING_OFF_SQES);
    CHECK(r->sqes != MAP_FAILED);
    r->sq_head = (void *)(r->queues + p->sq_off.head);
    r->sq_tail = (void *)(r->queues + p->sq_off.tail);
    r->cq_head = (void *)(r->queues + p->cq_off.head);
    r->cq_tail = (void *)(r->queues + p->cq_off.tail);
    r->cqes = (void *)(r->queues + p->cq_off.cqes);

    CHECK(syscall(SYS_io_uring_register, r->fd, IORING_REGISTER_FILES2, &table,
                  sizeof(table)) == 0);
    table.nr = BUFFER_REGIONS;
    CHECK(syscall(SYS_io_uring_register, r->fd, IORING_REGISTER_BUFFERS2,
                  &table, sizeof(table)) == 0);
    return 0;
}

static uint64_t now_ns(void)
{
    struct timespec now;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * SECOND + (uint64_t)now.tv_nsec;
}

static void wait_until(const struct ring *r, uint64_t deadline)
{
    uint64_t now = now_ns();
    if (now >= deadline) {
        return;
    }
    uint64_t remaining = deadline - now;
    struct __kernel_timespec ts = {
        .tv_sec = (int64_t)(remaining / SECOND),
        .tv_nsec = (int64_t)(remaining % SECOND),
    };
    struct io_uring_getevents_arg arg = {.ts = (uintptr_t)&ts};
    long rc = syscall(SYS_io_uring_enter, r->fd, 0, 1,
                      IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg,
                      sizeof(arg));

    CHECK(rc == 0 || (rc == -1 && (errno == ETIME || errno == EINTR)));
}

static struct io_uring_sqe *sqe_at(const struct ring *r, uint32_t tail)
{
    return &r->sqes[tail & (r->params.sq_entries - 1)];
}

static void publish(const struct ring *r, uint32_t tail, uint32_t count)
{
    if (count != 0) {
        atomic_store_explicit(r->sq_tail, tail + count, memory_order_release);
        /* No SQPOLL and a few entries at most: this fixture requires enter
         * to consume the whole publication. */
        CHECK(syscall(SYS_io_uring_enter, r->fd, count, 0, 0, NULL, 0) ==
              (long)count);
    }
}

static void prep_app_read(struct io_uring_sqe *sqe, struct app_read *app)
{
    CHECK(eventfd_write(app->fd, app->expected) == 0);
    *sqe = (struct io_uring_sqe){
        .opcode = IORING_OP_READ,
        .fd = app->fd,
        .addr = (uintptr_t)&app->value,
        .len = sizeof(app->value),
        .user_data = VSR_IO_USER_DATA(APP_OWNER, app->expected),
    };
}

static void reap(const struct ring *r, struct vsr_io_ring *kit,
                 struct vsr_io *io, struct app_read *app)
{
    uint32_t head = atomic_load_explicit(r->cq_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(r->cq_tail, memory_order_acquire);

    for (; head != tail; ++head) {
        const struct io_uring_cqe *cqe =
            &r->cqes[head & (r->params.cq_entries - 1)];

        if (VSR_IO_OWNER(cqe->user_data) == ENGINE_OWNER) {
            struct vsr_io_cqe record;

            CHECK(io != NULL);
            vsr_io_ring_cqe(kit, cqe, &record);
            CHECK(vsr_io_complete(io, &record, 1) == VSR_OK);
        } else {
            CHECK(!app->done);
            CHECK(cqe->user_data == VSR_IO_USER_DATA(APP_OWNER, app->expected));
            CHECK(cqe->res == (int)sizeof(app->value));
            CHECK(app->value == app->expected);
            app->done = true;
        }
    }
    atomic_store_explicit(r->cq_head, head, memory_order_release);
}

static uint64_t submit_batch(const struct ring *r, struct vsr_io_ring *kit,
                             struct vsr_io *io, struct app_read *append,
                             uint64_t now)
{
    uint32_t head = atomic_load_explicit(r->sq_head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(r->sq_tail, memory_order_relaxed);
    struct vsr_io_sqe records[BATCH];
    struct vsr_io_op ops[1];
    uint32_t count;
    uint32_t flags;
    uint64_t deadline;

    /* No replicas, callers with queued events, or handshakes in this case. */
    CHECK(vsr_io_poll(io, now, ops, 1, &count, &flags) == VSR_OK);
    CHECK(count == 0 && flags == 0);
    CHECK(head == tail);
    CHECK(r->params.sq_entries >= BATCH + (append != NULL));
    CHECK(vsr_io_prepare(io, now, records, BATCH, &count, &deadline) == VSR_OK);
    CHECK(count <= BATCH);
    CHECK(count == 0 || (records[count - 1].flags & VSR_IO_SQE_LINK) == 0);
    for (uint32_t i = 0; i < count; ++i) {
        CHECK(VSR_IO_OWNER(records[i].user_data) == ENGINE_OWNER);
        vsr_io_ring_prep(kit, &records[i], sqe_at(r, tail + i));
    }
    if (append != NULL) {
        /* The native SQE is between engine batches, not inside a chain. */
        CHECK(count != 0);
        prep_app_read(sqe_at(r, tail + count), append);
        ++count;
    }
    publish(r, tail, count);
    return deadline;
}

static void exercise_engine(const struct ring *r, struct vsr_io_ring *kit,
                            struct vsr_io *io, int peer, int event)
{
    struct app_read app = {.fd = event, .expected = 17};
    struct app_read *append = &app;
    struct vsr_io_node_status node;
    bool sent = false;
    bool closing = false;
    uint64_t limit = now_ns() + 5 * SECOND;

    CHECK(vsr_io_node_status(io, PEER, &node) == VSR_OK);
    CHECK(node.state == VSR_IO_NODE_PENDING && node.links == 0);
    for (;;) {
        struct vsr_io_stats stats;
        uint64_t now;
        uint64_t deadline;

        reap(r, kit, io, &app);
        now = now_ns();
        if (now >= limit) {
            fprintf(stderr, "timed out waiting for %s\n",
                    closing    ? "engine close"
                    : sent     ? "engine receive"
                    : app.done ? "the adopted link"
                               : "the native read");
        }
        CHECK(now < limit);
        vsr_io_get_stats(io, &stats);
        CHECK(stats.failure == 0);
        if (stats.closed) {
            CHECK(closing && stats.links == 0);
            break;
        }
        if (!closing) {
            CHECK(vsr_io_node_status(io, PEER, &node) == VSR_OK);
            CHECK(node.last_error == 0);
            if (!sent && app.done && node.state == VSR_IO_NODE_LINKED) {
                CHECK(node.links == 1 && stats.bytes_received == 0);
                /* A partial frame needs neither wire encoding nor a core. */
                CHECK(send(peer, "x", 1, MSG_NOSIGNAL) == 1);
                sent = true;
            }
            if (stats.bytes_received != 0) {
                CHECK(sent && stats.bytes_received == 1);
                CHECK(node.state == VSR_IO_NODE_LINKED);
                CHECK(vsr_io_close(io) == VSR_OK);
                closing = true;
            }
        }
        deadline = submit_batch(r, kit, io, append, now);
        append = NULL;
        wait_until(r, deadline < limit ? deadline : limit);
    }

    /* The receive and the link's teardown have completed. The caller still
     * owns its peer and can observe the shutdown performed by the engine. */
    char byte;
    CHECK(recv(peer, &byte, 1, MSG_DONTWAIT) == 0);
}

static void app_after_deinit(const struct ring *r, int event)
{
    struct app_read app = {.fd = event, .expected = 29};
    uint32_t tail = atomic_load_explicit(r->sq_tail, memory_order_relaxed);
    uint64_t limit = now_ns() + 5 * SECOND;

    CHECK(tail == atomic_load_explicit(r->sq_head, memory_order_acquire));
    prep_app_read(sqe_at(r, tail), &app);
    publish(r, tail, 1);
    while (!app.done) {
        CHECK(now_ns() < limit);
        wait_until(r, limit);
        /* Any stray engine CQE is an error, even with no engine to route to. */
        reap(r, NULL, NULL, &app);
    }
}

static void *storage(struct vsr_io_need need)
{
    void *base;

    CHECK(posix_memalign(&base, need.alignment, need.size) == 0);
    return base;
}

int main(void)
{
    struct ring r = {0};
    struct vsr_io_ring *kit;
    struct vsr_io *io;
    struct vsr_io_need kit_need;
    struct vsr_io_layout layout;
    int pair[2];
    int rc = ring_open(&r);

    if (rc == -ENOSYS || rc == -EPERM) {
        printf("skip: no usable io_uring (%s)\n", strerror(-rc));
        return 77;
    }
    if (rc != 0) {
        fprintf(stderr, "io_uring_setup: %s\n", strerror(-rc));
    }
    CHECK(rc == 0);

    const struct vsr_io_ring_options borrow = {
        .ring_fd = r.fd,
        .sqes = r.sqes,
        .sq_entries = r.params.sq_entries,
        .cq_entries = r.params.cq_entries,
        .file_slots = FILE_SLOTS,
        .buffer_regions = BUFFER_REGIONS,
    };
    CHECK(vsr_io_ring_layout(&borrow, &kit_need) == VSR_OK);
    void *kit_memory = storage(kit_need);
    CHECK(vsr_io_ring_init(kit_memory, kit_need.size, &borrow, &kit) == VSR_OK);
    const struct vsr_io_options options = {
        .executor = vsr_io_ring_registrar(kit),
        .node = 1,
        .handshake = VSR_IO_HANDSHAKE_TRUSTED,
        .limits = {.replicas = 1,
                   .nodes = 1,
                   .authorizations = 1,
                   .links = 1,
                   .link_queue = 1,
                   .streams = 1,
                   .stream_window = 1,
                   .events = 1,
                   .ops = 1,
                   .batch = BATCH,
                   .slabs = 16,
                   .slab_bytes = 4096,
                   .file_slots = FILE_SLOTS,
                   .buffer_regions = BUFFER_REGIONS},
        .buffer_group = 1,
        .owner = ENGINE_OWNER,
        .connect_backoff_ns = SECOND / 1000,
        .handshake_timeout_ns = SECOND,
        .send_coalesce_bytes = 4096,
        .stream_chunk_bytes = 1024,
    };
    CHECK(vsr_io_layout(&options, &layout) == VSR_OK);
    struct vsr_io_region metadata = {storage(layout.metadata),
                                     layout.metadata.size};
    struct vsr_io_region payload = {storage(layout.payload),
                                    layout.payload.size};

    CHECK(vsr_io_init(&options, &metadata, &payload, &io) == VSR_OK);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    int event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    CHECK(event >= 0);
    CHECK(vsr_io_node_set(io, PEER, NULL) == VSR_OK);
    CHECK(vsr_io_adopt(io, pair[0], PEER, 0) == VSR_OK);
    exercise_engine(&r, kit, io, pair[1], event);
    CHECK(vsr_io_deinit(io) == VSR_OK);
    free(payload.base);
    free(metadata.base);
    free(kit_memory);

    app_after_deinit(&r, event);
    CHECK(close(event) == 0);
    CHECK(close(pair[1]) == 0);
    CHECK(munmap(r.sqes, r.sqes_size) == 0);
    CHECK(munmap(r.queues, r.queues_size) == 0);
    CHECK(close(r.fd) == 0);
    puts("application-owned ring: engine linked, received and closed; native "
         "reads completed");
    return 0;
}
