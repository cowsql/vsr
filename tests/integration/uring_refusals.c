/* Drive the Linux test executor over a real ring, injecting enter errors
 * and low submission counts before the syscall. Pin which records were
 * placed, which were consumed, and when retry would break a LINK chain.
 * Exits 77 only if a ring cannot be opened (ENOSYS or EPERM). */
#define _GNU_SOURCE
#include "config.h"

#include "lib/check.h"
#include "lib/uring_executor.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SKIP 77

static struct uring_executor_options options(void)
{
    return (struct uring_executor_options){
        .sq_entries = 8,
        .cq_entries = 64,
        .sqpoll_cpu = UINT32_MAX,
    };
}

static int open_ring(const struct uring_executor_options *o,
                     struct vsr_io_executor *ex, void **memory)
{
    struct vsr_io_need need;
    int rc;

    CHECK(uring_executor_layout(o, &need) == VSR_OK);
    *memory = aligned_alloc(need.alignment, (need.size + need.alignment - 1) &
                                                ~(need.alignment - 1));
    CHECK(*memory != NULL);
    rc = uring_executor_init(*memory, need.size, o, ex);
    if (rc < 0) {
        free(*memory);
    }
    return rc;
}

enum enter_kind {
    ENTER_FLUSH = 1u << 0,   /* Submits without GETEVENTS: a mid-batch flush. */
    ENTER_SQ_WAIT = 1u << 1, /* IORING_ENTER_SQ_WAIT. */
    ENTER_EVENTS = 1u << 2,  /* GETEVENTS alone: a last enter, or reap's. */
    ENTER_WAIT = 1u << 3     /* GETEVENTS | EXT_ARG: a wait. */
};

/* A scripted reply for the next matching enters. Shortening goes through
 * the real syscall on the issuer thread, so the kernel really consumes the
 * prefix and advances SQ head rather than just reporting a count. */
static uint32_t fail_kinds;
static int fail_error;
static uint32_t fail_times;
static uint32_t fail_hits;
static uint32_t shorten_to;
static uint32_t enter_calls;
static uint32_t submit_calls;
static int (*real_enter)(const struct uring_executor_ring *ring,
                         uint32_t to_submit, uint32_t min_complete,
                         uint32_t flags, const void *arg, size_t arg_size);

static void plan(uint32_t kinds, int error, uint32_t times)
{
    fail_kinds = kinds;
    fail_error = error;
    fail_times = times;
    fail_hits = 0;
    shorten_to = 0;
}

static uint32_t enter_kind(uint32_t flags)
{
    if (flags & IORING_ENTER_SQ_WAIT) {
        return ENTER_SQ_WAIT;
    }
    if (flags & IORING_ENTER_EXT_ARG) {
        return ENTER_WAIT;
    }
    if (flags & IORING_ENTER_GETEVENTS) {
        return ENTER_EVENTS;
    }
    return ENTER_FLUSH;
}

static int scripted_enter(const struct uring_executor_ring *ring,
                          uint32_t to_submit, uint32_t min_complete,
                          uint32_t flags, const void *arg, size_t arg_size)
{
    enter_calls++;
    if (to_submit != 0) {
        submit_calls++;
    }
    if (fail_times > 0 && (fail_kinds & enter_kind(flags)) != 0) {
        fail_times--;
        fail_hits++;
        if (shorten_to == 0) {
            return fail_error;
        }
        CHECK(shorten_to < to_submit);
        to_submit = shorten_to;
    }
    return real_enter(ring, to_submit, min_complete, flags, arg, arg_size);
}

static void open_scripted(struct vsr_io_executor *ex)
{
    struct uring_executor_options o = options();
    void *memory;

    CHECK(open_ring(&o, ex, &memory) == 0);
    struct uring_executor *uring = ex->ctx;

    real_enter = uring->ring.enter;
    uring->ring.enter = scripted_enter;
    /* The scenario is isolated in a child process, which ends with _exit. */
}

static uint64_t clock_ns(void)
{
    struct timespec ts;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* `count` NOPs with user_data first, first + 1... */
static void nops(struct vsr_io_sqe *batch, uint32_t count, uint64_t first)
{
    memset(batch, 0, sizeof(*batch) * count);
    for (uint32_t i = 0; i < count; ++i) {
        batch[i].opcode = VSR_IO_SQE_NOP;
        batch[i].user_data = first + i;
    }
}

/* Reaps until user_data first..first + count - 1 have each completed once,
 * with 0; nothing else completes. */
static void collect_nops(const struct vsr_io_executor *ex, uint64_t first,
                         uint32_t count)
{
    bool seen[64] = {false};
    uint32_t got = 0;
    uint64_t deadline = clock_ns() + 2000000000u;

    CHECK(count <= 64);
    while (got < count) {
        struct vsr_io_cqe cqes[64];
        uint32_t n;

        CHECK(clock_ns() < deadline);
        CHECK(ex->ops->submit_and_wait(ex->ctx, NULL, 0, NULL, 1, 0,
                                       clock_ns() + 100000000u) == 0);
        n = ex->ops->reap(ex->ctx, cqes, 64);
        for (uint32_t i = 0; i < n; ++i) {
            CHECK(cqes[i].user_data >= first &&
                  cqes[i].user_data < first + count);
            CHECK(!seen[cqes[i].user_data - first]);
            CHECK(cqes[i].result == 0);
            seen[cqes[i].user_data - first] = true;
            got++;
        }
    }
}

/* The batch of the mid-batch scenarios: six NOPs, a chain of four, ten
 * more. On the 8-entry SQ the chain does not fit after the six: the flush
 * before it is the first enter of the call. */
static void midbatch(struct vsr_io_sqe *batch, uint64_t first)
{
    nops(batch, 20, first);
    for (uint32_t i = 6; i < 9; ++i) {
        batch[i].flags = VSR_IO_SQE_LINK;
    }
}

/* ------------------------------------------------------------------------
 * Scenarios
 * --------------------------------------------------------------------- */

/* A mid-batch flush failing with a shortage or an environment errno, or
 * leaving the SQ short (-EBUSY, no SQPOLL): the call returns it with the
 * records placed taken, never part of a chain; they stay in the SQ, the
 * next call submits them and goes on, and nothing is kept. */
static void scenario_midbatch_refused(void)
{
    static const int errors[] = {-ENOMEM, -EAGAIN, -ECONNRESET, 0};
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[20];
    struct vsr_io_cqe cqe;
    uint64_t first = 1000;

    open_scripted(&ex);
    for (size_t e = 0; e < sizeof(errors) / sizeof(errors[0]); ++e) {
        uint32_t taken = UINT32_MAX;

        midbatch(batch, first);
        plan(ENTER_FLUSH, errors[e], 1);
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 20, &taken, 0, 0, 0) ==
              (errors[e] != 0 ? errors[e] : -EBUSY));
        CHECK(fail_hits == 1);
        CHECK(taken == 6);
        CHECK(ex.ops->reap(ex.ctx, &cqe, 1) == 0); /* Still in the SQ. */
        taken = UINT32_MAX;
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch + 6, 14, &taken, 0, 0, 0) ==
              0);
        CHECK(taken == 14);
        collect_nops(&ex, first, 20);
        first += 100;
    }
}

/* A programming errno at the same flush is kept: every later call returns
 * it, and reap still copies the CQ. */
static void scenario_midbatch_programming(void)
{
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[20];
    struct vsr_io_cqe cqe;
    uint32_t taken = UINT32_MAX;

    open_scripted(&ex);
    midbatch(batch, 1000);
    plan(ENTER_FLUSH, -EFAULT, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 20, &taken, 0, 0, 0) ==
          -EFAULT);
    CHECK(taken == 6);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch + 6, 14, &taken, 0, 0, 0) ==
          -EFAULT);
    CHECK(taken == 0);
    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, NULL, 0, 0, 0) == -EFAULT);
    CHECK(ex.ops->reap(ex.ctx, &cqe, 1) == 0);
}

/* The room for a PROVIDE record's NOP and the first chain is made before
 * the PROVIDE runs: when making it fails, the call took nothing and the
 * buffers are not in the ring (its tail, which the executor publishes in
 * the caller's memory, has not moved). */
static void scenario_provide_room(void)
{
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[9];
    struct vsr_io_buffer buffers[2];
    struct vsr_io_region region;
    unsigned char *ring_memory = aligned_alloc(4096, 4096);
    static unsigned char pool[2][64];
    uint16_t tail;
    uint32_t taken = UINT32_MAX;

    CHECK(ring_memory != NULL);
    open_scripted(&ex);
    region.base = ring_memory;
    region.size = 4096;
    CHECK(ex.ops->buffer_ring(ex.ctx, 3, 4, 0, &region) == 0);
    /* Fill the SQ: the ninth NOP's flush fails, eight stay in the SQ. */
    nops(batch, 9, 1000);
    plan(ENTER_FLUSH, -ENOMEM, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 9, &taken, 0, 0, 0) ==
          -ENOMEM);
    CHECK(taken == 8);
    /* A NOP, then a PROVIDE: the room for both fails to be made. */
    for (uint16_t i = 0; i < 2; ++i) {
        buffers[i].base = pool[i];
        buffers[i].length = sizeof(pool[i]);
        buffers[i].id = i;
    }
    nops(batch, 2, 1008);
    batch[1].opcode = VSR_IO_SQE_PROVIDE;
    batch[1].buffer_group = 3;
    batch[1].addr = buffers;
    batch[1].length = 2;
    plan(ENTER_FLUSH, -ENOMEM, 1);
    taken = UINT32_MAX;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) ==
          -ENOMEM);
    CHECK(fail_hits == 1);
    CHECK(taken == 0);
    memcpy(&tail, ring_memory + offsetof(struct io_uring_buf_ring, tail),
           sizeof(tail));
    CHECK(tail == 0);
    taken = UINT32_MAX;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) == 0);
    CHECK(taken == 2);
    memcpy(&tail, ring_memory + offsetof(struct io_uring_buf_ring, tail),
           sizeof(tail));
    CHECK(tail == 2);
    collect_nops(&ex, 1000, 9); /* The PROVIDE does not complete. */
}

/* A batch's last enter: -EAGAIN and -EBUSY return 0 (completions must be
 * reaped first), -EINTR is entered again, another shortage or environment
 * errno is returned with every record taken; none is kept. A programming
 * errno is kept. */
static void scenario_last_enter(void)
{
    static const struct {
        int error;
        int returned;
    } cases[] = {{-EAGAIN, 0},
                 {-EBUSY, 0},
                 {-EINTR, 0},
                 {-ENOMEM, -ENOMEM},
                 {-EIO, -EIO}};
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[2];
    uint32_t taken;

    open_scripted(&ex);
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        nops(batch, 2, 1000 + 10 * c);
        plan(ENTER_EVENTS, cases[c].error, 1);
        taken = UINT32_MAX;
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) ==
              cases[c].returned);
        CHECK(fail_hits == 1);
        CHECK(taken == 2);
        collect_nops(&ex, 1000 + 10 * c, 2);
    }
    nops(batch, 2, 2000);
    plan(ENTER_EVENTS, -EINVAL, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) ==
          -EINVAL);
    CHECK(taken == 2);
    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, &taken, 0, 0, 0) == -EINVAL);
    CHECK(taken == 0);
}

/* The waits: -ETIME and -EINTR wait again, -EAGAIN and -EBUSY return 0,
 * another shortage or environment errno is returned with every record
 * taken and is not kept; a programming errno is kept. */
static void scenario_waits(void)
{
    static const struct {
        int error;
        int returned;
    } cases[] = {{-ETIME, 0}, {-EINTR, 0},        {-EAGAIN, 0},
                 {-EBUSY, 0}, {-ENOMEM, -ENOMEM}, {-ENETDOWN, -ENETDOWN}};
    struct vsr_io_executor ex;
    struct vsr_io_sqe nop;
    uint32_t taken;

    open_scripted(&ex);
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        uint64_t deadline = clock_ns() + 20000000u;

        nops(&nop, 1, 1000 + c);
        plan(ENTER_WAIT, cases[c].error, 1);
        taken = UINT32_MAX;
        /* The NOP completes at the last enter; a second is waited for. */
        CHECK(ex.ops->submit_and_wait(ex.ctx, &nop, 1, &taken, 2, 0,
                                      deadline) == cases[c].returned);
        CHECK(fail_hits == 1);
        CHECK(taken == 1);
        if (cases[c].error == -ETIME || cases[c].error == -EINTR) {
            CHECK(clock_ns() >= deadline); /* Waited on to the deadline. */
        }
        collect_nops(&ex, 1000 + c, 1);
    }
    nops(&nop, 1, 2000);
    plan(ENTER_WAIT, -EBADF, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, &nop, 1, &taken, 2, 0,
                                  clock_ns() + 20000000u) == -EBADF);
    CHECK(taken == 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, &taken, 0, 0, 0) == -EBADF);
}

/* reap's enter, made when deferred task work waits (an expired TIMEOUT):
 * a failure leaves what the CQ holds copied; any but a programming errno
 * is not kept. */
static void scenario_reap_enter(void)
{
    static const int errors[] = {-ENOMEM, -EIO, -EINVAL};
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[2];
    struct vsr_io_cqe cqes[4];

    open_scripted(&ex);
    for (size_t e = 0; e < sizeof(errors) / sizeof(errors[0]); ++e) {
        struct timespec pause = {0, 20000000};
        uint64_t first = 1000 + 10 * e;
        uint32_t taken;

        nops(batch, 2, first);
        batch[1].opcode = VSR_IO_SQE_TIMEOUT;
        batch[1].offset = 1000000; /* 1 ms */
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) == 0);
        CHECK(taken == 2);
        CHECK(nanosleep(&pause, NULL) == 0);
        plan(ENTER_EVENTS, errors[e], 1);
        CHECK(ex.ops->reap(ex.ctx, cqes, 4) == 1);
        CHECK(fail_hits == 1);
        CHECK(cqes[0].user_data == first && cqes[0].result == 0);
        if (errors[e] == -EINVAL) {
            CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, NULL, 0, 0, 0) ==
                  -EINVAL);
            break;
        }
        /* Not kept: the timeout's completion still arrives. */
        CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, NULL, 1, 0,
                                      clock_ns() + 1000000000u) == 0);
        CHECK(ex.ops->reap(ex.ctx, cqes, 4) == 1);
        CHECK(cqes[0].user_data == first + 1 && cqes[0].result == -ETIME);
    }
}

/* When a positive short cuts after a linking entry, neither a future
 * flush nor waiting, reaping or tearing down may offer the severed suffix. */
static void split_chain(bool during_flush)
{
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[20];
    struct vsr_io_cqe cqes[8];
    uint32_t taken = UINT32_MAX;

    open_scripted(&ex);
    struct uring_executor *uring = ex.ctx;

    /* Leave a completion already posted; a sticky split can prevent task
     * work for the linking NOP's completion, but not copying existing CQEs. */
    nops(batch, 1, 999);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 1, &taken, 0, 0, 0) == 0);
    CHECK(taken == 1);
    uint32_t start = atomic_load(uring->ring.sq_head);

    submit_calls = 0;
    midbatch(batch, 1000);
    batch[0].flags = VSR_IO_SQE_LINK;
    plan(during_flush ? ENTER_FLUSH : ENTER_EVENTS, 0, 1);
    shorten_to = 1;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, during_flush ? 20u : 2u,
                                  &taken, 2, 0,
                                  clock_ns() + 20000000u) == -EIO);
    CHECK(fail_hits == 1 && submit_calls == 1);
    CHECK(atomic_load(uring->ring.sq_head) - start == 1);
    CHECK(taken == (during_flush ? 6u : 2u)); /* Placed, not consumed. */

    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, &taken, 2, 0,
                                  VSR_NO_DEADLINE) == -EIO);
    CHECK(taken == 0);
    uint32_t before_reap = enter_calls;
    uint32_t reaped = ex.ops->reap(ex.ctx, cqes, 8);

    CHECK(reaped == 1 || reaped == 2);
    CHECK(enter_calls == before_reap);
    CHECK(cqes[0].user_data == 999 && cqes[0].result == 0);
    if (reaped == 2) {
        CHECK(cqes[1].user_data == 1000);
    }
    CHECK(atomic_load(uring->ring.sq_head) - start == 1);
    CHECK(uring_executor_deinit(&ex) == -EIO);
    CHECK(submit_calls == 1);
}

static void scenario_split_flush(void)
{
    split_chain(true);
}

static void scenario_split_final(void)
{
    split_chain(false);
}

/* A positive short exactly between chains leaves the next chain intact. */
static void scenario_short_between_chains(void)
{
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[4];
    struct vsr_io_cqe cqes[4];
    uint32_t taken = UINT32_MAX;

    open_scripted(&ex);
    nops(batch, 4, 1000);
    batch[0].flags = VSR_IO_SQE_LINK;
    batch[2].flags = VSR_IO_SQE_LINK;
    plan(ENTER_EVENTS, 0, 1);
    shorten_to = 2;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 4, &taken, 4, 0,
                                  clock_ns() + 20000000u) == 0);
    CHECK(fail_hits == 1 && submit_calls == 1 && enter_calls == 1 &&
          taken == 4);
    CHECK(ex.ops->reap(ex.ctx, cqes, 4) == 2);
    CHECK(cqes[0].user_data == 1000 && cqes[0].result == 0);
    CHECK(cqes[1].user_data == 1001 && cqes[1].result == 0);
    collect_nops(&ex, 1002, 2);
    CHECK(submit_calls == 2);
    CHECK(uring_executor_deinit(&ex) == 0);
}

/* NEED_WAKEUP can be visible before the kernel rechecks the tail and goes
 * to sleep. Withholding the syscall alone cannot keep an entry pending.
 * Give the driver a private tail and flags until teardown retries the wake;
 * then expose the published entry to the real kernel, not the local tail. */
static struct {
    struct uring_executor_ring *ring;
    _Atomic uint32_t *kernel_tail;
    _Atomic uint32_t *kernel_flags;
    _Atomic uint32_t tail;
    _Atomic uint32_t flags;
    uint32_t start;
    uint32_t held_wakes;
    bool released;
    bool checked_cancel_enter;
} sqpoll_gate;

static int drain_enter(const struct uring_executor_ring *ring,
                       uint32_t to_submit, uint32_t min_complete,
                       uint32_t flags, const void *arg, size_t arg_size)
{
    uint32_t tail = atomic_load(ring->sq_tail);

    CHECK(to_submit == 0);
    CHECK(tail == sqpoll_gate.start + 1);
    if (!sqpoll_gate.released) {
        CHECK(flags & IORING_ENTER_SQ_WAKEUP);
        CHECK(atomic_load(sqpoll_gate.kernel_tail) == sqpoll_gate.start);
        CHECK(atomic_load(ring->sq_head) == sqpoll_gate.start);
        /* Hold back the submit wake and the first teardown wake. Success
         * from enter alone must not be taken as consumption. */
        if (sqpoll_gate.held_wakes < 2) {
            sqpoll_gate.held_wakes++;
            return 0;
        }
        sqpoll_gate.ring->sq_tail = sqpoll_gate.kernel_tail;
        sqpoll_gate.ring->sq_flags = sqpoll_gate.kernel_flags;
        atomic_store_explicit(sqpoll_gate.kernel_tail, tail,
                              memory_order_release);
        sqpoll_gate.released = true;
    }
    if ((flags & (IORING_ENTER_GETEVENTS | IORING_ENTER_SQ_WAKEUP)) ==
        IORING_ENTER_GETEVENTS) {
        CHECK(atomic_load(ring->sq_head) == tail);
        sqpoll_gate.checked_cancel_enter = true;
    }
    return real_enter(ring, to_submit, min_complete, flags, arg, arg_size);
}

/* Start teardown with one published entry pending. Cancel must follow
 * consumption of that entry without publishing a second, local-only entry. */
static void scenario_sqpoll_drain(void)
{
    struct uring_executor_options o = options();
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[2];
    const struct timespec step = {.tv_nsec = 1000000};
    uint32_t taken;
    void *memory;

    o.sqpoll_idle_ms = 10;
    int rc = open_ring(&o, &ex, &memory);

    if (rc == -EPERM) {
        _exit(SKIP);
    }
    CHECK(rc == 0);
    struct uring_executor *uring = ex.ctx;
    struct uring_executor_ring *ring = &uring->ring;
    uint64_t deadline = clock_ns() + 2000000000u;

    /* Let the wake poll submitted by init reach the kernel first. */
    sqpoll_gate.start = atomic_load(ring->sq_tail);
    while (atomic_load(ring->sq_head) != sqpoll_gate.start) {
        CHECK(clock_ns() < deadline);
        CHECK(nanosleep(&step, NULL) == 0);
    }
    sqpoll_gate.ring = ring;
    sqpoll_gate.kernel_tail = ring->sq_tail;
    sqpoll_gate.kernel_flags = ring->sq_flags;
    atomic_store(&sqpoll_gate.tail, sqpoll_gate.start);
    atomic_store(&sqpoll_gate.flags, IORING_SQ_NEED_WAKEUP);
    ring->sq_tail = &sqpoll_gate.tail;
    ring->sq_flags = &sqpoll_gate.flags;
    real_enter = ring->enter;
    ring->enter = drain_enter;
    nops(batch, 2, 1000);
    batch[0].opcode = VSR_IO_SQE_TIMEOUT;
    batch[0].offset = 60000000000u;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 1, &taken, 0, 0, 0) == 0);
    CHECK(taken == 1 && sqpoll_gate.held_wakes == 1);
    CHECK(atomic_load(ring->sq_tail) - atomic_load(ring->sq_head) == 1);
    vsr_io_ring_prep(uring->kit, &batch[1],
                     &ring->sqes[ring->sq_local_tail & ring->sq_mask]);
    ring->sq_local_tail++;
    CHECK(uring_executor_deinit(&ex) == 0);
    CHECK(sqpoll_gate.checked_cancel_enter);
    free(memory);
}

/* ------------------------------------------------------------------------
 * Driver
 * --------------------------------------------------------------------- */

struct scenario {
    const char *name;
    void (*run)(void);
};

static const struct scenario scenarios[] = {
    {"split_flush", scenario_split_flush},
    {"split_final", scenario_split_final},
    {"short_between_chains", scenario_short_between_chains},
    {"sqpoll_drain", scenario_sqpoll_drain},
    {"midbatch_refused", scenario_midbatch_refused},
    {"midbatch_programming", scenario_midbatch_programming},
    {"provide_room", scenario_provide_room},
    {"last_enter", scenario_last_enter},
    {"waits", scenario_waits},
    {"reap_enter", scenario_reap_enter},
};

int main(void)
{
    struct uring_executor_options o = options();
    struct vsr_io_executor probe;
    void *memory;
    bool failed = false;
    const char *only = getenv("VSR_URING_REFUSAL");
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);
    rc = open_ring(&o, &probe, &memory);
    if (rc == -ENOSYS || rc == -EPERM) {
        printf("skip: no usable io_uring (%s)\n", strerror(-rc));
        return SKIP;
    }
    CHECK(rc == 0);
    CHECK(uring_executor_deinit(&probe) == 0);
    free(memory);
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); ++i) {
        int status;
        pid_t pid;

        if (only != NULL && strcmp(only, scenarios[i].name) != 0) {
            continue;
        }
        fflush(stdout);
        pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            scenarios[i].run();
            /* _exit tears down the scenario, including any refused batch. */
            _exit(0);
        }
        CHECK(waitpid(pid, &status, 0) == pid);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            printf("%s: PASS\n", scenarios[i].name);
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == SKIP) {
            printf("%s: SKIP\n", scenarios[i].name);
        } else {
            printf("%s: FAIL\n", scenarios[i].name);
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
