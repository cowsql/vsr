/* Linux test executor over the borrowed-ring kit (docs/design/io/uring.md). */
#define _GNU_SOURCE
#include "config.h"

#include "lib/uring_executor.h"

#include "checked.h"
#include "io/errors.h"

#include <endian.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

_Static_assert(offsetof(struct io_uring_params, sq_off) == 40 &&
                   offsetof(struct io_uring_params, cq_off) == 80 &&
                   offsetof(struct io_uring_getevents_arg, min_wait_usec) ==
                       12 &&
                   offsetof(struct io_uring_getevents_arg, ts) == 16 &&
                   offsetof(struct io_uring_rsrc_register, data) == 16 &&
                   offsetof(struct io_uring_napi, opcode) == 5 &&
                   offsetof(struct io_uring_napi, op_param) == 8 &&
                   offsetof(struct io_uring_sync_cancel_reg, timeout) == 16,
               "setup, register and enter arguments keep the kernel's offsets");
_Static_assert(sizeof(struct io_uring_params) == 120 &&
                   sizeof(struct io_uring_getevents_arg) == 24 &&
                   sizeof(struct io_uring_rsrc_register) == 32 &&
                   sizeof(struct io_uring_rsrc_update) == 16 &&
                   sizeof(struct io_uring_napi) == 16 &&
                   sizeof(struct io_uring_sync_cancel_reg) == 64,
               "setup, register and enter arguments keep the kernel's sizes");
_Static_assert(sizeof(_Atomic uint32_t) == sizeof(uint32_t),
               "queue cursors are addressed as atomics in place");

#define NS_PER_SEC UINT64_C(1000000000)
/* deinit's drain: each cancel round waits this long for requests already
 * completing, and the whole drain gives up after the limit. */
#define DRAIN_STEP_NS UINT64_C(10000000)    /* 10 ms */
#define DRAIN_LIMIT_NS UINT64_C(1000000000) /* 1 s */
/* A register call of this kind takes the argument's size as nr_args. */
#define REGISTER_SIZED(type) ((unsigned)sizeof(type))

static uint64_t as_u64(const void *pointer)
{
    return (uint64_t)(uintptr_t)pointer;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    uint64_t ns;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    ns = (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
    return ns < VSR_NO_DEADLINE ? ns : VSR_NO_DEADLINE - 1;
}

static void to_timespec(uint64_t ns, struct __kernel_timespec *ts)
{
    ts->tv_sec = (int64_t)(ns / NS_PER_SEC);
    ts->tv_nsec = (int64_t)(ns % NS_PER_SEC);
}

static uint32_t round_pow2(uint32_t value)
{
    uint32_t result = 1;

    while (result < value) {
        result <<= 1;
    }
    return result;
}

static int ring_setup(uint32_t entries, struct io_uring_params *params)
{
    long rc = syscall(__NR_io_uring_setup, (unsigned long)entries, params);

    return rc < 0 ? -errno : (int)rc;
}

/* io_uring_enter through the registered ring index once there is one. */
static int enter_syscall(const struct uring_executor_ring *ring,
                         uint32_t to_submit, uint32_t min_complete,
                         uint32_t flags, const void *arg, size_t arg_size)
{
    long rc = syscall(__NR_io_uring_enter, (unsigned long)ring->enter_fd,
                      (unsigned long)to_submit, (unsigned long)min_complete,
                      (unsigned long)(flags | ring->enter_flags), arg,
                      (unsigned long)arg_size);

    return rc < 0 ? -errno : (int)rc;
}

static int register_at(int fd, unsigned opcode, const void *arg,
                       unsigned nr_args)
{
    long rc = syscall(__NR_io_uring_register, (unsigned long)fd,
                      (unsigned long)opcode, arg, (unsigned long)nr_args);

    return rc < 0 ? -errno : (int)rc;
}

/* The owning driver uses the registered ring index once there is one. */
static int ring_register(const struct uring_executor_ring *ring,
                         unsigned opcode, const void *arg, unsigned nr_args)
{
    if (ring->enter_flags & IORING_ENTER_REGISTERED_RING) {
        opcode |= (unsigned)IORING_REGISTER_USE_REGISTERED_RING;
    }
    return register_at(ring->enter_fd, opcode, arg, nr_args);
}

struct uring_plan {
    struct vsr_io_ring_options kit;
    size_t total;
    size_t page;
    unsigned setup;
};

static size_t page_size(void)
{
    long page = sysconf(_SC_PAGESIZE);

    if (page <= 0 || ((unsigned long)page & ((unsigned long)page - 1)) != 0) {
        return 4096;
    }
    return (size_t)page;
}

static unsigned setup_flags(const struct uring_executor_options *options)
{
    /* SQPOLL excludes DEFER_TASKRUN, COOP_TASKRUN and TASKRUN_FLAG (-EINVAL
     * at setup): the SQ thread runs the task work. */
    unsigned flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_SUBMIT_ALL |
                     IORING_SETUP_NO_SQARRAY | IORING_SETUP_CQSIZE;

    if (options->sqpoll_idle_ms > 0) {
        flags |= IORING_SETUP_SQPOLL;
        if (options->sqpoll_cpu != UINT32_MAX) {
            flags |= IORING_SETUP_SQ_AFF;
        }
    } else {
        /* TASKRUN_FLAG: the kernel raises IORING_SQ_TASKRUN when deferred
         * task work waits for an enter, which reap() then issues. */
        flags |= IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_COOP_TASKRUN |
                 IORING_SETUP_TASKRUN_FLAG;
    }
    return flags;
}

static int plan(const struct uring_executor_options *options,
                struct uring_plan *out)
{
    struct vsr_io_need need;
    int rc;

    if (options == NULL || options->reserved != 0 || options->sq_entries == 0 ||
        options->cq_entries < 2 * (uint64_t)options->sq_entries) {
        return VSR_EINVAL;
    }
    /* Bounds before rounding (the largest rounded count fits as well). */
    out->kit = (struct vsr_io_ring_options){
        .sq_entries = options->sq_entries,
        .cq_entries = options->cq_entries,
        .file_slots = options->file_slots,
        .buffer_regions = options->buffer_regions,
    };
    rc = vsr_io_ring_layout(&out->kit, &need);
    if (rc != VSR_OK) {
        return rc;
    }
    out->kit.sq_entries = round_pow2(out->kit.sq_entries);
    out->kit.cq_entries = round_pow2(out->kit.cq_entries);
    rc = vsr_io_ring_layout(&out->kit, &need);
    if (rc != VSR_OK) {
        return rc;
    }
    out->page = page_size();
    out->setup = setup_flags(options);
    return vsr_size_add(sizeof(struct uring_executor), need.size, &out->total)
               ? VSR_OK
               : VSR_ELIMIT;
}

int uring_executor_layout(const struct uring_executor_options *options,
                          struct vsr_io_need *need)
{
    struct uring_plan layout;
    int rc;

    if (need == NULL) {
        return VSR_EINVAL;
    }
    rc = plan(options, &layout);
    if (rc != VSR_OK) {
        return rc;
    }
    need->size = layout.total;
    need->alignment = layout.page;
    return VSR_OK;
}

static void consume_wake(struct uring_executor *uring,
                         const struct io_uring_cqe *cqe)
{
    uint64_t value;
    ssize_t n;

    /* Reset the counter; EAGAIN when another completion already did. */
    n = read(uring->wake_fd, &value, sizeof(value));
    (void)n;
    if (!(cqe->flags & IORING_CQE_F_MORE)) {
        uring->wake_armed = 0; /* Re-armed by the next submit_and_wait. */
    }
}

/* ------------------------------------------------------------------------
 * The ring: SQ and CQ bookkeeping over the shared memory
 * --------------------------------------------------------------------- */

/* Publish only complete chains. Never use a wake-only return as the
 * number consumed under SQPOLL; only the SQ thread advances head there. */
static uint32_t sq_head(const struct uring_executor_ring *ring)
{
    return atomic_load_explicit(ring->sq_head, memory_order_acquire);
}

/* Free SQ slots. The acquire load pairs with the kernel's release of the
 * head after it read the SQEs, so a slot is never overwritten early. */
static uint32_t ring_sq_space(const struct uring_executor_ring *ring)
{
    return ring->sq_entries - (ring->sq_local_tail - sq_head(ring));
}

/* The next free SQE; the caller ensured the space. */
static struct io_uring_sqe *ring_get_sqe(struct uring_executor_ring *ring)
{
    struct io_uring_sqe *sqe = &ring->sqes[ring->sq_local_tail & ring->sq_mask];

    ring->sq_local_tail++;
    return sqe;
}

/* Kernel-side conditions that need an enter: a full CQ whose overflow list
 * waits to be flushed, or deferred task work (TASKRUN_FLAG). */
static bool ring_cq_needs_enter(const struct uring_executor_ring *ring)
{
    return (atomic_load_explicit(ring->sq_flags, memory_order_relaxed) &
            (IORING_SQ_CQ_OVERFLOW | IORING_SQ_TASKRUN)) != 0;
}

/* Under SQPOLL, whether the SQ thread sleeps and needs SQ_WAKEUP; the full
 * fence orders the tail store before the flags load, so a thread that goes
 * to sleep after checking the tail is not missed. */
static bool ring_sqpoll_needs_wakeup(const struct uring_executor_ring *ring)
{
    atomic_thread_fence(memory_order_seq_cst);
    return (atomic_load_explicit(ring->sq_flags, memory_order_relaxed) &
            IORING_SQ_NEED_WAKEUP) != 0;
}

/* The only enter that can submit anything. Inspect the actual prefix
 * after each enter, before an EINTR retry, before making more room, and
 * before any wait. A non-SQPOLL ring has no other submitter. */
static int ring_submit(struct uring_executor *uring, bool get_events)
{
    struct uring_executor_ring *ring = &uring->ring;
    bool sqpoll = (ring->setup & IORING_SETUP_SQPOLL) != 0;

    if (uring->failure != 0) {
        return uring->failure;
    }
    atomic_store_explicit(ring->sq_tail, ring->sq_local_tail,
                          memory_order_release);
    for (;;) {
        uint32_t head = sq_head(ring);
        uint32_t submit = sqpoll ? 0 : ring->sq_local_tail - head;
        uint32_t flags = 0;
        int rc;

        if (sqpoll && ring_sqpoll_needs_wakeup(ring)) {
            flags |= IORING_ENTER_SQ_WAKEUP;
        }
        if (get_events || ring_cq_needs_enter(ring)) {
            flags |= IORING_ENTER_GETEVENTS;
        }
        if (submit == 0 && flags == 0) {
            return 0;
        }
        rc = ring->enter(ring, submit, 0, flags, NULL, 0);
        if (submit != 0) {
            uint32_t after = sq_head(ring);
            uint32_t consumed = after - head;

            if (consumed > 0 && consumed < submit &&
                (ring->sqes[(after - 1) & ring->sq_mask].flags &
                 IOSQE_IO_LINK) != 0) {
                /* Re-entering would run the suffix without its dependency. */
                uring->failure = -EIO;
                return -EIO;
            }
        }
        if (rc != -EINTR) {
            return rc;
        }
    }
}

/* A wait is not a submission. If a non-SQPOLL submit was short, the
 * caller first gets a chance to reap and call submit_and_wait again. */
static int ring_wait(struct uring_executor_ring *ring, uint32_t wait_nr,
                     const struct __kernel_timespec *ts, uint32_t min_wait_us)
{
    struct io_uring_getevents_arg arg = {
        .min_wait_usec = min_wait_us,
        .ts = as_u64(ts),
    };
    uint32_t flags = IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG;

    if ((ring->setup & IORING_SETUP_SQPOLL) && ring_sqpoll_needs_wakeup(ring)) {
        flags |= IORING_ENTER_SQ_WAKEUP;
    }
    return ring->enter(ring, 0, wait_nr, flags, &arg, sizeof(arg));
}

/* Completions posted and not consumed: [head, tail). The acquire load of
 * the tail pairs with the kernel's release after writing the CQEs. */
static uint32_t ring_cq_ready(const struct uring_executor_ring *ring,
                              uint32_t *head)
{
    *head = atomic_load_explicit(ring->cq_head, memory_order_relaxed);
    return atomic_load_explicit(ring->cq_tail, memory_order_acquire) - *head;
}

/* Returns `seen` CQEs to the kernel; the release store orders the reads
 * of the entries before the head that lets the kernel reuse them. */
static void ring_cq_advance(struct uring_executor_ring *ring, uint32_t head,
                            uint32_t seen)
{
    if (seen > 0) {
        atomic_store_explicit(ring->cq_head, head + seen, memory_order_release);
    }
}

static uint32_t uring_reap(void *ctx, struct vsr_io_cqe *cqes,
                           uint32_t capacity)
{
    struct uring_executor *uring = ctx;
    struct uring_executor_ring *ring = &uring->ring;
    uint32_t head;
    uint32_t ready;
    uint32_t seen = 0;
    uint32_t n = 0;

    /* Deferred task work or an overflowed CQ: an enter with GETEVENTS and
     * no minimum posts what is due without blocking. */
    if (uring->failure == 0 && ring_cq_needs_enter(ring)) {
        int rc;

        do {
            rc = ring->enter(ring, 0, 0, IORING_ENTER_GETEVENTS, NULL, 0);
        } while (rc == -EINTR);
        /* Only a programming errno is kept; the CQ is copied anyway. */
        if (rc < 0 && vsr_io_errno_class(rc) == VSR_IO_ERRNO_PROGRAMMING) {
            uring->failure = rc;
        }
    }
    ready = ring_cq_ready(ring, &head);
    for (uint32_t at = head; at != head + ready; ++at) {
        const struct io_uring_cqe *cqe = &ring->cqes[at & ring->cq_mask];

        if (cqe->user_data == URING_EXECUTOR_WAKE_USER_DATA) {
            consume_wake(uring, cqe);
            seen++;
            continue;
        }
        if (n == capacity) {
            break;
        }
        vsr_io_ring_cqe(uring->kit, cqe, &cqes[n]);
        n++;
        seen++;
    }
    ring_cq_advance(ring, head, seen);
    return n;
}

/* ------------------------------------------------------------------------
 * Submission and waiting
 * --------------------------------------------------------------------- */

static int fail(struct uring_executor *uring, int error)
{
    if (uring->failure == 0) {
        uring->failure = error;
    }
    return uring->failure;
}

/* A ring error met while submitting or waiting: a programming errno is kept
 * (invariant 10), any other is returned once and the next call tries
 * again. */
static int refuse(struct uring_executor *uring, int error)
{
    if (vsr_io_errno_class(error) == VSR_IO_ERRNO_PROGRAMMING) {
        return fail(uring, error);
    }
    return error;
}

/* Makes room for `count` SQEs, submitting what the SQ holds; under SQPOLL
 * a full SQ waits (SQ_WAIT) for the SQ thread to consume entries. */
static int ensure_space(struct uring_executor *uring, uint32_t count)
{
    struct uring_executor_ring *ring = &uring->ring;

    while (ring_sq_space(ring) < count) {
        int rc = ring_submit(uring, false);

        if (rc < 0) {
            return rc;
        }
        if (ring_sq_space(ring) >= count) {
            break;
        }
        if (!(ring->setup & IORING_SETUP_SQPOLL)) {
            return -EBUSY;
        }
        rc = ring->enter(ring, 0, 0, IORING_ENTER_SQ_WAIT, NULL, 0);
        if (rc < 0 && rc != -EINTR) {
            return rc;
        }
    }
    return 0;
}

static int arm_wake(struct uring_executor *uring)
{
    struct io_uring_sqe *sqe;
    uint32_t events = POLLIN;
    int rc = ensure_space(uring, 1);

    if (rc != 0) {
        return rc;
    }
    sqe = ring_get_sqe(&uring->ring);
    memset(sqe, 0, sizeof(*sqe));
    /* A multishot poll: len carries the poll flags, poll32_events the mask
     * as a 32-bit word (its halves swapped on big-endian hosts). */
    sqe->opcode = IORING_OP_POLL_ADD;
    sqe->fd = uring->wake_fd;
    sqe->len = IORING_POLL_ADD_MULTI;
#if __BYTE_ORDER == __BIG_ENDIAN
    events = (events << 16) | (events >> 16);
#endif
    sqe->poll32_events = events;
    sqe->user_data = URING_EXECUTOR_WAKE_USER_DATA;
    uring->wake_armed = 1;
    return 0;
}

/* Records up to the first without LINK: one chain, placed in one submit. It
 * ends before a GETDENTS too, which is never part of one. */
static uint32_t chain_length(const struct vsr_io_sqe *sqes, uint32_t count)
{
    uint32_t n = 1;

    while (n < count && (sqes[n - 1].flags & VSR_IO_SQE_LINK) &&
           sqes[n].opcode != VSR_IO_SQE_GETDENTS) {
        n++;
    }
    return n;
}

/* What a record the executor runs itself must be: no flag, not chained to a
 * LINK record before it. */
static bool stands_alone(const struct vsr_io_sqe *sqes, uint32_t i)
{
    return sqes[i].flags == 0 &&
           (i == 0 || (sqes[i - 1].flags & VSR_IO_SQE_LINK) == 0);
}

/* A PROVIDE record the executor runs itself. Any other PROVIDE is rejected
 * in the batch walk, which knows whether the previous record linked to it. */
static bool provide_valid(const struct vsr_io_sqe *sqes, uint32_t i)
{
    return sqes[i].opcode == VSR_IO_SQE_PROVIDE && stands_alone(sqes, i);
}

/* PROVIDE records take effect before anything of the batch reaches the
 * kernel, so a receive armed in the same batch sees the buffers; a failed
 * one completes through an injected NOP carrying its errno. The room for
 * those NOPs is made beforehand (first_room); only a batch it was capped for
 * flushes here. */
static int provide_records(struct uring_executor *uring,
                           const struct vsr_io_sqe *sqes, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        int rc;

        if (!provide_valid(sqes, i)) {
            continue;
        }
        rc = vsr_io_ring_provide(uring->kit, sqes[i].buffer_group, sqes[i].addr,
                                 sqes[i].length);
        if (rc != 0) {
            int space = ensure_space(uring, 1);

            if (space != 0) {
                return space;
            }
            vsr_io_ring_inject_result(ring_get_sqe(&uring->ring), &sqes[i], rc,
                                      false);
        }
    }
    return 0;
}

/* The room to make before any PROVIDE record runs: a NOP for each one, in
 * case it fails, and the first chain (or GETDENTS) after them, so that a
 * call that ran its PROVIDE records takes at least that chain. A chain
 * longer than the SQ needs one entry at a time. Capped at the SQ. */
static uint32_t first_room(const struct vsr_io_sqe *sqes, uint32_t count,
                           uint32_t entries, uint32_t *provides)
{
    uint32_t room = 0;
    bool first = true;

    *provides = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t chain;

        if (provide_valid(sqes, i)) {
            (*provides)++;
            room++;
            continue;
        }
        if (!first) {
            continue;
        }
        first = false;
        chain = sqes[i].opcode == VSR_IO_SQE_GETDENTS
                    ? 1
                    : chain_length(sqes + i, count - i);
        room += chain > entries ? 1 : chain;
    }
    return room < entries ? room : entries;
}

/* Places the batch in the SQ. On a ring error it returns the errno with
 * *taken the records placed so far, which stay in the SQ for the next
 * enter; a programming errno is kept (refuse). So is any error that would
 * leave *taken inside a chain longer than the SQ, or at 0 once a PROVIDE
 * record has run: only a batch that outsizes the SQ meets those. */
static int submit_records(struct uring_executor *uring,
                          const struct vsr_io_sqe *sqes, uint32_t count,
                          uint32_t *taken)
{
    uint32_t entries = uring->ring.sq_entries;
    uint32_t provides;
    uint32_t i = 0;
    int rc = ensure_space(uring, first_room(sqes, count, entries, &provides));

    if (rc != 0) {
        return refuse(uring, rc); /* Nothing ran. */
    }
    rc = provide_records(uring, sqes, count);
    if (rc != 0) {
        return fail(uring, rc);
    }
    while (i < count) {
        uint32_t chain;

        if (provide_valid(sqes, i)) {
            i++;
            *taken = i;
            continue;
        }
        if (sqes[i].opcode == VSR_IO_SQE_GETDENTS) {
            rc = ensure_space(uring, 1);
            if (rc != 0) {
                return i == 0 && provides > 0 ? fail(uring, rc)
                                              : refuse(uring, rc);
            }
            struct io_uring_sqe *sqe = ring_get_sqe(&uring->ring);

            if (stands_alone(sqes, i)) {
                vsr_io_ring_prep(uring->kit, &sqes[i], sqe);
            } else {
                vsr_io_ring_inject_result(sqe, &sqes[i], -EINVAL, false);
            }
            i++;
            *taken = i;
            continue;
        }
        chain = chain_length(sqes + i, count - i);
        /* A chain longer than the SQ cannot be submitted as one: every
         * record of it fails alone. */
        bool too_long = chain > entries;

        for (uint32_t j = 0; j < chain; ++j) {
            const struct vsr_io_sqe *record = &sqes[i + j];
            struct io_uring_sqe *sqe;
            bool last = j + 1 == chain;

            if (j == 0 || too_long) {
                rc = ensure_space(uring, too_long ? 1 : chain);
                if (rc != 0) {
                    return j > 0 || (i == 0 && provides > 0)
                               ? fail(uring, rc)
                               : refuse(uring, rc);
                }
            }
            sqe = ring_get_sqe(&uring->ring);
            if (too_long) {
                vsr_io_ring_inject_result(sqe, record, -EINVAL, false);
                continue;
            }
            if (record->opcode == VSR_IO_SQE_PROVIDE) {
                /* Standalone PROVIDEs already ran in the prepass. */
                vsr_io_ring_inject_result(sqe, record, -EINVAL,
                                          (record->flags & VSR_IO_SQE_LINK) !=
                                              0);
            } else {
                vsr_io_ring_prep(uring->kit, record, sqe);
            }
            if (last) {
                /* A chain spans neither batches nor a GETDENTS. */
                sqe->flags = (uint8_t)(sqe->flags & ~IOSQE_IO_LINK);
            }
        }
        i += chain;
        *taken = i;
    }
    return 0;
}

/* True when a wake completion sits in the CQ; *scan skips what was seen. */
static bool wake_pending(const struct uring_executor *uring, uint32_t *scan)
{
    const struct uring_executor_ring *ring = &uring->ring;
    uint32_t head;
    uint32_t ready = ring_cq_ready(ring, &head);
    uint32_t tail = head + ready;
    uint32_t at = *scan;

    if (at - head > ready) {
        at = head;
    }
    for (; at != tail; ++at) {
        if (ring->cqes[at & ring->cq_mask].user_data ==
            URING_EXECUTOR_WAKE_USER_DATA) {
            *scan = at;
            return true;
        }
    }
    *scan = tail;
    return false;
}

static int uring_submit_and_wait(void *ctx, const struct vsr_io_sqe *sqes,
                                 uint32_t count, uint32_t *taken, uint32_t want,
                                 uint64_t min_wait_ns, uint64_t deadline_ns)
{
    struct uring_executor *uring = ctx;
    struct uring_executor_ring *ring = &uring->ring;
    uint64_t start = monotonic_ns();
    uint64_t window_end;
    uint32_t placed = 0;
    uint32_t scan;
    int rc;

    if (taken == NULL) {
        taken = &placed;
    }
    *taken = 0;
    if (uring->failure != 0) {
        return uring->failure;
    }
    if ((count > 0 && sqes == NULL) || want > ring->cq_entries) {
        return -EINVAL;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (sqes[i].user_data == URING_EXECUTOR_WAKE_USER_DATA) {
            return -EINVAL;
        }
    }
    scan = atomic_load_explicit(ring->cq_head, memory_order_relaxed);
    if (!uring->wake_armed) {
        rc = arm_wake(uring);
        if (rc != 0) {
            return refuse(uring, rc);
        }
    }
    rc = submit_records(uring, sqes, count, taken);
    if (rc != 0) {
        return rc;
    }
    /* Every record is in the SQ: from here on an error is returned with
     * *taken == count. Submit the rest and run deferred task work without
     * waiting, so that completions already due are in the CQ before
     * deciding to wait. */
    rc = ring_submit(uring, true);
    if (rc < 0 && rc != -EAGAIN && rc != -EBUSY) {
        return refuse(uring, rc);
    }

    if (!(ring->setup & IORING_SETUP_SQPOLL) &&
        sq_head(ring) != ring->sq_local_tail) {
        return 0; /* A boundary short or CQ pressure; do not wait yet. */
    }

    window_end = min_wait_ns > VSR_NO_DEADLINE - start ? VSR_NO_DEADLINE
                                                       : start + min_wait_ns;
    for (;;) {
        struct __kernel_timespec ts;
        const struct __kernel_timespec *timeout = NULL;
        uint32_t head;
        uint32_t available;
        uint32_t wait_nr;
        uint32_t min_us = 0;
        uint64_t now;
        uint64_t limit;

        if (wake_pending(uring, &scan)) {
            return 0;
        }
        available = ring_cq_ready(ring, &head);
        if (available >= want) {
            return 0;
        }
        now = monotonic_ns();
        if (deadline_ns != VSR_NO_DEADLINE && now >= deadline_ns) {
            return 0;
        }
        if (min_wait_ns > 0 && available >= 1 && now >= window_end) {
            return 0;
        }
        limit = deadline_ns;
        if (min_wait_ns > 0 && now < window_end) {
            /* Batching window: the kernel waits for `want`, returning at
             * the window's end once one completion exists. A wake inside
             * the window returns at its end at the latest. */
            wait_nr = want;
            if (deadline_ns > window_end && deadline_ns != VSR_NO_DEADLINE) {
                uint64_t us = (window_end - now + 999) / 1000;

                min_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
            } else if (deadline_ns == VSR_NO_DEADLINE) {
                /* Without a timeout the kernel's minimum would act as
                 * one; wait for the window explicitly instead. */
                limit = window_end;
            }
        } else {
            /* One more completion at a time, so that a wake (a single
             * completion) always ends the wait. */
            wait_nr = available + 1;
        }
        if (limit != VSR_NO_DEADLINE) {
            to_timespec(limit - now, &ts);
            timeout = &ts;
        }
        rc = ring_wait(ring, wait_nr, timeout, min_us);
        if (rc == -EAGAIN || rc == -EBUSY) {
            return 0; /* Completions must be reaped first. */
        }
        if (rc < 0 && rc != -ETIME && rc != -EINTR) {
            return refuse(uring, rc);
        }
    }
}

/* ------------------------------------------------------------------------
 * Registration
 * --------------------------------------------------------------------- */

/* The kernel refuses a file table larger than RLIMIT_NOFILE with -EMFILE;
 * the soft limit is raised by the table size, within the hard limit. */
static int raise_nofile(uint32_t slots)
{
    struct rlimit limit;

    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        return -errno;
    }
    if (limit.rlim_cur >= slots) {
        return 0;
    }
    limit.rlim_cur = limit.rlim_max - limit.rlim_cur > slots
                         ? limit.rlim_cur + slots
                         : limit.rlim_max;
    return setrlimit(RLIMIT_NOFILE, &limit) == 0 ? 0 : -errno;
}

static int uring_register_files(void *ctx, uint32_t slots)
{
    struct uring_executor *uring = ctx;
    struct io_uring_rsrc_register reg;
    int rc;

    if (uring->kit->files_registered > 0) {
        return -EBUSY;
    }
    if (slots == 0 || slots > uring->options.file_slots) {
        return -EINVAL;
    }
    memset(&reg, 0, sizeof(reg));
    reg.nr = slots;
    reg.flags = IORING_RSRC_REGISTER_SPARSE;
    rc = ring_register(&uring->ring, IORING_REGISTER_FILES2, &reg,
                       REGISTER_SIZED(reg));
    if (rc == -EMFILE && raise_nofile(slots) == 0) {
        rc = ring_register(&uring->ring, IORING_REGISTER_FILES2, &reg,
                           REGISTER_SIZED(reg));
    }
    if (rc < 0) {
        return rc;
    }
    uring->kit->files_registered = slots;
    return 0;
}

static int uring_update_file(void *ctx, uint32_t slot, int fd)
{
    struct uring_executor *uring = ctx;
    struct io_uring_rsrc_update up;
    int file = fd < 0 ? -1 : fd;
    int rc;

    if (slot >= uring->kit->files_registered) {
        return -EINVAL;
    }
    memset(&up, 0, sizeof(up));
    up.offset = slot;
    up.data = as_u64(&file);
    /* nr_args is the number of descriptors; the result the number
     * installed. */
    rc = ring_register(&uring->ring, IORING_REGISTER_FILES_UPDATE, &up, 1);
    if (rc < 0) {
        return rc;
    }
    if (rc != 1) {
        return -EINVAL;
    }
    /* The table holds its own reference: the executor owns the
     * descriptor from here, and closing the slot closes the file. */
    if (file >= 0) {
        (void)close(file);
    }
    return 0;
}

static int uring_register_buffers(void *ctx, uint32_t regions)
{
    struct uring_executor *uring = ctx;
    struct io_uring_rsrc_register reg;
    int rc;

    if (uring->kit->buffers_registered > 0) {
        return -EBUSY;
    }
    if (regions == 0 || regions > uring->options.buffer_regions) {
        return -EINVAL;
    }
    memset(&reg, 0, sizeof(reg));
    reg.nr = regions;
    reg.flags = IORING_RSRC_REGISTER_SPARSE;
    rc = ring_register(&uring->ring, IORING_REGISTER_BUFFERS2, &reg,
                       REGISTER_SIZED(reg));
    if (rc < 0) {
        return rc;
    }
    uring->kit->buffers_registered = regions;
    return 0;
}

static int uring_update_buffer(void *ctx, uint32_t index,
                               const struct vsr_io_region *region)
{
    struct uring_executor *uring = ctx;
    struct vsr_io_registrar registrar = vsr_io_ring_registrar(uring->kit);

    return registrar.ops->update_buffer(registrar.ctx, index, region);
}

static int uring_buffer_ring(void *ctx, uint16_t group, uint32_t entries,
                             uint32_t flags, const struct vsr_io_region *memory)
{
    struct uring_executor *uring = ctx;
    struct vsr_io_registrar registrar = vsr_io_ring_registrar(uring->kit);

    return registrar.ops->buffer_ring(registrar.ctx, group, entries, flags,
                                      memory);
}

static int uring_provide(void *ctx, uint16_t group,
                         const struct vsr_io_buffer *buffers, uint32_t count)
{
    struct uring_executor *uring = ctx;

    return vsr_io_ring_provide(uring->kit, group, buffers, count);
}

/* ------------------------------------------------------------------------
 * Clock, entropy, wake
 * --------------------------------------------------------------------- */

static uint64_t uring_now(void *ctx)
{
    (void)ctx;
    return monotonic_ns();
}

static void uring_random(void *ctx, void *bytes, size_t size)
{
    unsigned char *at = bytes;

    (void)ctx;
    while (size > 0) {
        ssize_t n = getrandom(at, size, 0);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            abort(); /* The test cannot run without entropy. */
        }
        at += n;
        size -= (size_t)n;
    }
}

static void uring_wake(void *ctx)
{
    const struct uring_executor *uring = ctx;
    uint64_t one = 1;
    ssize_t n;

    do {
        n = write(uring->wake_fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    /* EAGAIN: the counter is saturated, a wake is already pending. */
}

static const struct vsr_io_executor_ops uring_executor_ops = {
    .now = uring_now,
    .random = uring_random,
    .submit_and_wait = uring_submit_and_wait,
    .reap = uring_reap,
    .register_files = uring_register_files,
    .update_file = uring_update_file,
    .register_buffers = uring_register_buffers,
    .update_buffer = uring_update_buffer,
    .buffer_ring = uring_buffer_ring,
    .provide = uring_provide,
    .wake = uring_wake,
};

/* ------------------------------------------------------------------------
 * Lifecycle
 * --------------------------------------------------------------------- */

static void *map_pages(int fd, size_t size, uint64_t offset)
{
    void *at = mmap(NULL, size, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_POPULATE, fd, (off_t)offset);

    return at == MAP_FAILED ? NULL : at;
}

static void unmap_ring(struct uring_executor_ring *ring)
{
    if (ring->rings != NULL) {
        (void)munmap(ring->rings, ring->rings_size);
        ring->rings = NULL;
    }
    if (ring->sqes != NULL) {
        (void)munmap(ring->sqes, ring->sqes_size);
        ring->sqes = NULL;
    }
    ring->cqes = NULL;
}

/* Maps the rings and the SQE array the kernel allocated (one mapping for
 * both rings, IORING_FEAT_SINGLE_MMAP) and resolves the ring words from
 * the offsets setup returned. */
static int map_ring(struct uring_executor *uring,
                    const struct io_uring_params *p,
                    const struct uring_plan *layout)
{
    struct uring_executor_ring *ring = &uring->ring;
    unsigned char *rings;
    size_t rings_size;
    size_t sqes_size;
    size_t cqes_size;

    if (p->sq_entries != layout->kit.sq_entries ||
        p->cq_entries != layout->kit.cq_entries ||
        !vsr_size_mul(p->sq_entries, sizeof(struct io_uring_sqe), &sqes_size) ||
        !vsr_size_mul(p->cq_entries, sizeof(struct io_uring_cqe), &cqes_size) ||
        !vsr_size_add(p->cq_off.cqes, cqes_size, &rings_size) ||
        p->sq_off.head > rings_size - sizeof(uint32_t) ||
        p->sq_off.tail > rings_size - sizeof(uint32_t) ||
        p->sq_off.flags > rings_size - sizeof(uint32_t) ||
        p->cq_off.head > rings_size - sizeof(uint32_t) ||
        p->cq_off.tail > rings_size - sizeof(uint32_t)) {
        return -EINVAL;
    }
    ring->rings_size = rings_size;
    ring->rings = map_pages(ring->fd, rings_size, IORING_OFF_SQ_RING);
    if (ring->rings == NULL) {
        return -errno;
    }
    ring->sqes_size = sqes_size;
    ring->sqes = map_pages(ring->fd, ring->sqes_size, IORING_OFF_SQES);
    if (ring->sqes == NULL) {
        int rc = -errno;

        unmap_ring(ring);
        return rc;
    }
    rings = ring->rings;
    ring->setup = p->flags;
    ring->sq_entries = p->sq_entries;
    ring->sq_mask = p->sq_entries - 1;
    ring->sq_local_tail = 0;
    ring->sq_head = (void *)(rings + p->sq_off.head);
    ring->sq_tail = (void *)(rings + p->sq_off.tail);
    ring->sq_flags = (void *)(rings + p->sq_off.flags);
    ring->cq_entries = p->cq_entries;
    ring->cq_mask = p->cq_entries - 1;
    ring->cq_head = (void *)(rings + p->cq_off.head);
    ring->cq_tail = (void *)(rings + p->cq_off.tail);
    ring->cqes = (void *)(rings + p->cq_off.cqes);
    return 0;
}

/* Registers the ring descriptor: enter and register take its index from
 * here on. */
static int register_ring_fd(struct uring_executor_ring *ring)
{
    struct io_uring_rsrc_update up;
    int rc;

    memset(&up, 0, sizeof(up));
    up.offset = UINT32_MAX; /* Any free index. */
    up.data = (uint64_t)(unsigned)ring->fd;
    rc = ring_register(ring, IORING_REGISTER_RING_FDS, &up, 1);
    if (rc < 0) {
        return rc;
    }
    if (rc != 1 || up.offset > INT_MAX) {
        return -EINVAL;
    }
    ring->enter_fd = (int)up.offset;
    ring->enter_flags = IORING_ENTER_REGISTERED_RING;
    return 0;
}

static void unregister_ring_fd(struct uring_executor_ring *ring)
{
    struct io_uring_rsrc_update up;

    if (!(ring->enter_flags & IORING_ENTER_REGISTERED_RING)) {
        return;
    }
    memset(&up, 0, sizeof(up));
    up.offset = (uint32_t)ring->enter_fd;
    /* Best effort: closing the ring releases the index at exit anyway. */
    (void)ring_register(ring, IORING_UNREGISTER_RING_FDS, &up, 1);
    ring->enter_fd = ring->fd;
    ring->enter_flags = 0;
}

/* Discards every posted completion, noting the wake poll's end. */
static void discard_completions(struct uring_executor *uring)
{
    struct uring_executor_ring *ring = &uring->ring;
    uint32_t head;
    uint32_t ready = ring_cq_ready(ring, &head);

    for (uint32_t at = head; at != head + ready; ++at) {
        const struct io_uring_cqe *cqe = &ring->cqes[at & ring->cq_mask];

        if (cqe->user_data == URING_EXECUTOR_WAKE_USER_DATA &&
            !(cqe->flags & IORING_CQE_F_MORE)) {
            uring->wake_armed = 0;
        }
    }
    ring_cq_advance(ring, head, ready);
}

/* The SQ thread can still consume entries already published. Wait for
 * those, not the local tail, before cancel: a request the thread has not
 * started yet would escape a cancel-all. Never publish from teardown. */
static int finish_sq_poll(struct uring_executor *uring, uint64_t limit)
{
    struct uring_executor_ring *ring = &uring->ring;
    uint32_t tail = atomic_load_explicit(ring->sq_tail, memory_order_relaxed);
    const struct timespec step = {.tv_nsec = 1000000};

    while (sq_head(ring) != tail) {
        uint32_t flags = ring_cq_needs_enter(ring) ? IORING_ENTER_GETEVENTS : 0;

        if (monotonic_ns() >= limit) {
            return -ETIME;
        }
        if (ring_sqpoll_needs_wakeup(ring)) {
            flags |= IORING_ENTER_SQ_WAKEUP;
        }
        if (flags != 0) {
            int rc = ring->enter(ring, 0, 0, flags, NULL, 0);

            if (rc < 0 && rc != -EINTR && rc != -EAGAIN && rc != -EBUSY) {
                return rc;
            }
        }
        discard_completions(uring);
        (void)nanosleep(&step, NULL);
    }
    return 0;
}

/* Best effort for cancellable requests. Nothing here submits an SQE, not
 * even when a split left an already published suffix on a non-SQPOLL ring.
 * Cancel is not a substitute for seeing terminal completions for work that
 * can outlive it, for instance a zero-copy send still awaiting notification. */
static int drain(struct uring_executor *uring)
{
    struct uring_executor_ring *ring = &uring->ring;
    uint64_t limit = monotonic_ns() + DRAIN_LIMIT_NS;
    int rc;

    if (ring->setup & IORING_SETUP_SQPOLL) {
        rc = finish_sq_poll(uring, limit);
        if (rc < 0) {
            return rc;
        }
    }
    do {
        struct io_uring_sync_cancel_reg cancel = {
            .fd = -1,
            .flags = IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL,
        };
        int found;

        to_timespec(DRAIN_STEP_NS, &cancel.timeout);
        found = ring_register(ring, IORING_REGISTER_SYNC_CANCEL, &cancel, 1);
        /* Run deferred task work and make CQ room without submitting. */
        rc = ring->enter(ring, 0, 0, IORING_ENTER_GETEVENTS, NULL, 0);
        discard_completions(uring);
        if (rc < 0 && rc != -EINTR && rc != -EBUSY && rc != -EAGAIN) {
            return rc;
        }
        if ((found == 0 || found == -ENOENT) && rc >= 0 &&
            !ring_cq_needs_enter(ring)) {
            return 0;
        }
        if (found < 0 && found != -ENOENT && found != -ETIME &&
            found != -EALREADY && found != -EINTR) {
            return found;
        }
    } while (monotonic_ns() < limit);
    return -ETIME;
}

static int close_ring(struct uring_executor *uring)
{
    int rc = uring->failure;

    if (uring->ring.fd >= 0 && uring->ring.cqes != NULL) {
        int drained = drain(uring);

        if (rc == 0) {
            rc = drained;
        }
    }
    unregister_ring_fd(&uring->ring);
    /* The kernel can still write its own mapped pages after close. */
    unmap_ring(&uring->ring);
    if (uring->ring.fd >= 0) {
        (void)close(uring->ring.fd);
        uring->ring.fd = -1;
        uring->ring.enter_fd = -1;
    }
    if (uring->wake_fd >= 0) {
        (void)close(uring->wake_fd);
        uring->wake_fd = -1;
    }
    return rc;
}

int uring_executor_init(void *memory, size_t size,
                        const struct uring_executor_options *options,
                        struct vsr_io_executor *out)
{
    struct uring_plan layout;
    struct uring_executor *uring = memory;
    struct io_uring_params params;
    int rc;

    if (memory == NULL || options == NULL || out == NULL ||
        plan(options, &layout) != VSR_OK ||
        ((uintptr_t)memory & (layout.page - 1)) != 0 || size < layout.total) {
        return -EINVAL;
    }
    memset(memory, 0, layout.total);
    uring->options = *options;
    uring->ring.fd = -1;
    uring->ring.enter_fd = -1;
    uring->wake_fd = -1;
    uring->ring.enter = enter_syscall;

    memset(&params, 0, sizeof(params));
    params.flags = layout.setup;
    params.cq_entries = options->cq_entries;
    if (layout.setup & IORING_SETUP_SQPOLL) {
        params.sq_thread_idle = options->sqpoll_idle_ms;
        params.sq_thread_cpu = options->sqpoll_cpu;
    }
    rc = ring_setup(options->sq_entries, &params);
    if (rc < 0) {
        return rc;
    }
    uring->ring.fd = rc;
    uring->ring.enter_fd = rc;
    rc = map_ring(uring, &params, &layout);
    if (rc < 0) {
        goto fail;
    }
    rc = register_ring_fd(&uring->ring);
    if (rc < 0) {
        goto fail;
    }
    layout.kit.sqes = uring->ring.sqes;
    layout.kit.ring_fd = uring->ring.fd;
    rc = vsr_io_ring_init(uring->kit_memory,
                          size - offsetof(struct uring_executor, kit_memory),
                          &layout.kit, &uring->kit);
    if (rc != VSR_OK) {
        rc = -EINVAL;
        goto fail;
    }
    /* Unlike an application attaching a kit, this driver registers the
     * tables on demand through the executor interface. */
    uring->kit->files_registered = 0;
    uring->kit->buffers_registered = 0;
    if (options->napi_busy_poll_us > 0) {
        struct io_uring_napi napi;

        /* Registration with dynamic tracking: the ring learns the NAPI ids
         * of the sockets it polls (both values are 0, the layout older
         * kernels read as padding). */
        memset(&napi, 0, sizeof(napi));
        napi.busy_poll_to = options->napi_busy_poll_us;
        napi.opcode = IO_URING_NAPI_REGISTER_OP;
        napi.op_param = IO_URING_NAPI_TRACKING_DYNAMIC;
        rc = ring_register(&uring->ring, IORING_REGISTER_NAPI, &napi, 1);
        if (rc < 0) {
            goto fail;
        }
    }
    uring->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (uring->wake_fd < 0) {
        rc = -errno;
        goto fail;
    }
    rc = arm_wake(uring);
    if (rc == 0) {
        rc = ring_submit(uring, false);
    }
    if (rc < 0) {
        goto fail;
    }
    out->ops = &uring_executor_ops;
    out->ctx = uring;
    return 0;

fail:
    (void)close_ring(uring);
    return rc;
}

int uring_executor_deinit(struct vsr_io_executor *executor)
{
    int rc;

    if (executor == NULL || executor->ctx == NULL) {
        return 0;
    }
    rc = close_ring(executor->ctx);
    executor->ops = NULL;
    executor->ctx = NULL;
    return rc;
}
