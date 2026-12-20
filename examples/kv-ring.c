#define _GNU_SOURCE
#include "config.h"

#include "kv-ring.h"

#include <errno.h>
#include <linux/io_uring.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SECOND UINT64_C(1000000000)

enum { SQ_ENTRIES = 64, CQ_ENTRIES = 256 };

struct kv_ring {
    int fd;
    unsigned char *queues;
    size_t queues_size;
    struct io_uring_sqe *sqes;
    size_t sqes_size;
    struct io_uring_cqe *cqes;
    _Atomic uint32_t *sq_head, *sq_tail, *sq_flags, *cq_head, *cq_tail;
    uint32_t *sq_array;
    void *kit_memory;
    struct vsr_io_ring *kit;
};

static unsigned setup_flags(void)
{
    unsigned flags = IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL;

#ifdef IORING_SETUP_NO_SQARRAY
    flags |= IORING_SETUP_NO_SQARRAY;
#endif
#if defined(IORING_SETUP_SINGLE_ISSUER) &&                                     \
    defined(IORING_SETUP_DEFER_TASKRUN) &&                                     \
    defined(IORING_SETUP_COOP_TASKRUN) &&                                      \
    defined(IORING_SETUP_TASKRUN_FLAG) && defined(IORING_SQ_TASKRUN)
    flags |= IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
             IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
#endif
    return flags;
}

/* The baseline kernel shares one mapping between SQ and CQ (SINGLE_MMAP).
 * Without NO_SQARRAY the SQ index array also lies in this mapping. */
static int map_ring(struct kv_ring *ring, const struct io_uring_params *p)
{
    const size_t cq_bytes = CQ_ENTRIES * sizeof(*ring->cqes);
    const size_t array_bytes = SQ_ENTRIES * sizeof(*ring->sq_array);
    size_t bytes;

    if (p->sq_entries != SQ_ENTRIES || p->cq_entries != CQ_ENTRIES) {
        return -EINVAL;
    }
    if (p->cq_off.cqes > SIZE_MAX - cq_bytes ||
        p->sq_off.array > SIZE_MAX - array_bytes) {
        return -EOVERFLOW;
    }
    bytes = p->cq_off.cqes + cq_bytes;
    if (p->sq_off.array != 0 && p->sq_off.array + array_bytes > bytes) {
        bytes = p->sq_off.array + array_bytes;
    }
    ring->queues_size = bytes;
    ring->queues = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                        ring->fd, IORING_OFF_SQ_RING);
    if (ring->queues == MAP_FAILED) {
        return -errno;
    }
    ring->sqes_size = SQ_ENTRIES * sizeof(*ring->sqes);
    ring->sqes = mmap(NULL, ring->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                      ring->fd, IORING_OFF_SQES);
    if (ring->sqes == MAP_FAILED) {
        return -errno;
    }
    ring->sq_head = (void *)(ring->queues + p->sq_off.head);
    ring->sq_tail = (void *)(ring->queues + p->sq_off.tail);
    ring->sq_flags = (void *)(ring->queues + p->sq_off.flags);
    ring->cq_head = (void *)(ring->queues + p->cq_off.head);
    ring->cq_tail = (void *)(ring->queues + p->cq_off.tail);
    ring->cqes = (void *)(ring->queues + p->cq_off.cqes);
    if (p->sq_off.array != 0) {
        ring->sq_array = (void *)(ring->queues + p->sq_off.array);
    }
    return 0;
}

static int register_at(const struct kv_ring *ring, unsigned opcode,
                       const void *arg, size_t count)
{
    long rc = syscall(SYS_io_uring_register, (unsigned long)ring->fd,
                      (unsigned long)opcode, arg, (unsigned long)count);

    return rc < 0 ? -errno : (int)rc;
}

static int register_sparse(const struct kv_ring *ring, unsigned opcode,
                           uint32_t slots)
{
    const struct io_uring_rsrc_register table = {
        .nr = slots,
        .flags = IORING_RSRC_REGISTER_SPARSE,
    };

    return register_at(ring, opcode, &table, sizeof(table));
}

static int init_kit(struct kv_ring *ring, const struct io_uring_params *p,
                    uint32_t file_slots, uint32_t buffer_regions)
{
    const struct vsr_io_ring_options options = {
        .ring_fd = ring->fd,
        .sqes = ring->sqes,
        .sq_entries = p->sq_entries,
        .cq_entries = p->cq_entries,
        .file_slots = file_slots,
        .buffer_regions = buffer_regions,
    };
    struct vsr_io_need need;
    int rc = vsr_io_ring_layout(&options, &need);

    if (rc != VSR_OK) {
        return rc == VSR_ELIMIT ? -EOVERFLOW : -EINVAL;
    }
    rc = posix_memalign(&ring->kit_memory, need.alignment, need.size);
    if (rc != 0) {
        return -rc;
    }
    rc = vsr_io_ring_init(ring->kit_memory, need.size, &options, &ring->kit);
    return rc == VSR_OK ? 0 : -EINVAL;
}

int kv_ring_open(struct kv_ring **out, uint32_t file_slots,
                 uint32_t buffer_regions, bool *no_ring)
{
    struct io_uring_params p = {
        .cq_entries = CQ_ENTRIES,
        .flags = setup_flags(),
    };
    struct kv_ring *ring;
    long fd;
    int rc;

    *out = NULL;
    *no_ring = false;
    ring = calloc(1, sizeof(*ring));
    if (ring == NULL) {
        return -ENOMEM;
    }
    fd = syscall(SYS_io_uring_setup, (unsigned long)SQ_ENTRIES, &p);
    if (fd < 0) {
        rc = -errno;
        *no_ring = rc == -ENOSYS || rc == -EPERM;
        free(ring);
        return rc;
    }
    ring->fd = (int)fd;
    ring->queues = MAP_FAILED;
    ring->sqes = MAP_FAILED;
    rc = map_ring(ring, &p);
    if (rc == 0) {
        rc = register_sparse(ring, IORING_REGISTER_FILES2, file_slots);
    }
    if (rc == 0) {
        rc = register_sparse(ring, IORING_REGISTER_BUFFERS2, buffer_regions);
    }
    if (rc == 0) {
        rc = init_kit(ring, &p, file_slots, buffer_regions);
    }
    if (rc != 0) {
        kv_ring_close(ring);
        return rc;
    }
    *out = ring;
    return 0;
}

struct vsr_io_registrar kv_ring_registrar(struct kv_ring *ring)
{
    return vsr_io_ring_registrar(ring->kit);
}

static uint32_t pending(const struct kv_ring *ring)
{
    uint32_t tail = atomic_load_explicit(ring->sq_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(ring->sq_head, memory_order_acquire);

    return tail - head;
}

uint32_t kv_ring_room(const struct kv_ring *ring)
{
    return SQ_ENTRIES - pending(ring);
}

void kv_ring_publish(struct kv_ring *ring, const struct vsr_io_sqe *records,
                     uint32_t count)
{
    uint32_t tail = atomic_load_explicit(ring->sq_tail, memory_order_relaxed);

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t slot = (tail + i) % SQ_ENTRIES;

        vsr_io_ring_prep(ring->kit, &records[i], &ring->sqes[slot]);
        if (ring->sq_array != NULL) {
            ring->sq_array[slot] = slot;
        }
    }
    atomic_store_explicit(ring->sq_tail, tail + count, memory_order_release);
}

static uint32_t ready(const struct kv_ring *ring, uint32_t *head)
{
    *head = atomic_load_explicit(ring->cq_head, memory_order_relaxed);
    return atomic_load_explicit(ring->cq_tail, memory_order_acquire) - *head;
}

uint32_t kv_ring_reap(struct kv_ring *ring, struct vsr_io_cqe *out,
                      uint32_t capacity)
{
    uint32_t head;
    uint32_t count = ready(ring, &head);

    if (count > capacity) {
        count = capacity;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t slot = (head + i) % CQ_ENTRIES;

        vsr_io_ring_cqe(ring->kit, &ring->cqes[slot], &out[i]);
    }
    atomic_store_explicit(ring->cq_head, head + count, memory_order_release);
    return count;
}

static int enter(const struct kv_ring *ring, uint32_t submit, unsigned want,
                 const struct io_uring_getevents_arg *arg)
{
    unsigned flags = IORING_ENTER_GETEVENTS;
    size_t size = 0;

    if (arg != NULL) {
        flags |= IORING_ENTER_EXT_ARG;
        size = sizeof(*arg);
    }
    long rc =
        syscall(SYS_io_uring_enter, (unsigned long)ring->fd,
                (unsigned long)submit, (unsigned long)want,
                (unsigned long)flags, (const void *)arg, (unsigned long)size);

    return rc < 0 ? -errno : (int)rc;
}

static int enter_status(int rc)
{
    switch (rc) {
    case -EINTR:
    case -ETIME:
    case -EAGAIN:
    case -EBUSY:
        return 0;
    default:
        return rc < 0 ? rc : 0;
    }
}

static bool needs_flush(const struct kv_ring *ring)
{
    unsigned mask = IORING_SQ_CQ_OVERFLOW;
#ifdef IORING_SQ_TASKRUN
    mask |= IORING_SQ_TASKRUN;
#endif
    return (atomic_load_explicit(ring->sq_flags, memory_order_relaxed) &
            mask) != 0;
}

static int monotonic_ns(uint64_t *at)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return -errno;
    }
    *at = (uint64_t)now.tv_sec * SECOND + (uint64_t)now.tv_nsec;
    return 0;
}

static struct __kernel_timespec interval(uint64_t ns)
{
    return (struct __kernel_timespec){
        .tv_sec = (int64_t)(ns / SECOND),
        .tv_nsec = (int64_t)(ns % SECOND),
    };
}

int kv_ring_enter(struct kv_ring *ring, uint64_t deadline_ns)
{
    uint32_t submit = pending(ring);
    uint32_t head;

    /* Enter without a minimum first: a short submission or CQ pressure must
     * return to the loop to reap/retry, not wait on an unsubmitted entry. */
    if (submit != 0 || needs_flush(ring)) {
        int rc = enter(ring, submit, 0, NULL);

        if (rc < 0) {
            return enter_status(rc);
        }
        if ((uint32_t)rc < submit) {
            /* Linux ends a linked chain at the end of one enter. A suffix
             * cannot be retried on its own if the short enter cut the link. */
            uint32_t sq_head =
                atomic_load_explicit(ring->sq_head, memory_order_acquire);

            if (rc > 0 && (ring->sqes[(sq_head - 1) % SQ_ENTRIES].flags &
                           IOSQE_IO_LINK) != 0) {
                return -EIO;
            }
            return 0;
        }
    }
    if (ready(ring, &head) != 0) {
        return 0;
    }
    if (deadline_ns == VSR_NO_DEADLINE) {
        return enter_status(enter(ring, 0, 1, NULL));
    }
    uint64_t now;
    int rc = monotonic_ns(&now);
    if (rc < 0) {
        return rc;
    }
    if (deadline_ns <= now) {
        return 0;
    }
    const struct __kernel_timespec ts = interval(deadline_ns - now);
    const struct io_uring_getevents_arg arg = {.ts = (uintptr_t)&ts};

    return enter_status(enter(ring, 0, 1, &arg));
}

int kv_ring_cancel(struct kv_ring *ring)
{
    struct io_uring_sync_cancel_reg cancel = {
        .fd = -1,
        .flags = IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL,
    };
    uint64_t start, elapsed = 0;
    int rc;

    if (pending(ring) != 0) {
        return -EBUSY;
    }
    rc = monotonic_ns(&start);
    if (rc < 0) {
        return rc;
    }
    do {
        cancel.timeout = interval(SECOND - elapsed);
        rc = register_at(ring, IORING_REGISTER_SYNC_CANCEL, &cancel, 1);
        if (rc <= 0) {
            /* Success isn't proof of quiescence: the caller owns the CQEs. */
            return rc == -ENOENT ? 0 : rc;
        }
        /* Run deferred cancellation task work before another round. Without
         * this enter the same requests can look pending in every round. */
        rc = enter(ring, 0, 0, NULL);
        if (rc < 0 && rc != -EINTR) {
            return rc;
        }
        uint64_t now;
        rc = monotonic_ns(&now);
        if (rc < 0) {
            return rc;
        }
        elapsed = now - start;
    } while (elapsed < SECOND);
    return -ETIME;
}

void kv_ring_close(struct kv_ring *ring)
{
    if (ring == NULL) {
        return;
    }
    if (ring->sqes != MAP_FAILED) {
        (void)munmap(ring->sqes, ring->sqes_size);
    }
    if (ring->queues != MAP_FAILED) {
        (void)munmap(ring->queues, ring->queues_size);
    }
    (void)close(ring->fd);
    free(ring->kit_memory);
    free(ring);
}
