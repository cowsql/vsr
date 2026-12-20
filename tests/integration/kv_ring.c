/* Check the example's queue and ownership rules at the Linux syscall seam.
 * Script a short enter and startup failures that real rings rarely produce. */
#define _GNU_SOURCE
#include "config.h"

#include "kv-ring.h"
#include "lib/check.h"

#include <errno.h>
#include <linux/io_uring.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>

#define SECOND UINT64_C(1000000000)

enum { SQ = 64, CQ = 256, FD = 27, FILES = 17, BUFFERS = 2 };

static struct queues {
    _Alignas(struct io_uring_cqe) _Atomic uint32_t sq_head;
    _Atomic uint32_t sq_tail, sq_flags, cq_head, cq_tail;
} *queues;
#define CQ_OFFSET sizeof(struct queues)
#define ARRAY_OFFSET (CQ_OFFSET + CQ * sizeof(struct io_uring_cqe))
static struct io_uring_sqe sqes[SQ];
static bool fd_open, queues_mapped, sqes_mapped, indexed;
static unsigned registrations;
static int setup_error, mmap_error, files_error, buffers_error;
static int cancel_error;
static unsigned cancels;
static bool cancel_timeouts, cancel_needs_flush, cancel_stalled;
static uint64_t clock_now = 7 * SECOND + 100, clock_step;
static uint32_t prep_tail, prepared;

struct enter_step {
    uint32_t submit, want;
    int result; /* Positive counts advance the kernel SQ head. */
    uint64_t timeout;
};
static const struct enter_step *steps;
static size_t steps_left;

long __wrap_syscall(long number, ...);
void *__wrap_mmap(void *addr, size_t length, int prot, int flags, int fd,
                  off_t offset);
int __wrap_munmap(void *addr, size_t length);
int __wrap_close(int fd);
int __wrap_clock_gettime(clockid_t clock, struct timespec *now);
void __wrap_vsr_io_ring_prep(struct vsr_io_ring *kit,
                             const struct vsr_io_sqe *record,
                             struct io_uring_sqe *sqe);
void __real_vsr_io_ring_prep(struct vsr_io_ring *kit,
                             const struct vsr_io_sqe *record,
                             struct io_uring_sqe *sqe);

static void post(struct io_uring_cqe cqe);

static long failure(int error)
{
    errno = error;
    return -1;
}

static long fake_setup(unsigned long entries, struct io_uring_params *p)
{
    CHECK(entries == SQ && p->cq_entries == CQ);
    CHECK((p->flags & (IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CQSIZE)) ==
          (IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CQSIZE));
    CHECK((p->flags & (IORING_SETUP_SQPOLL | IORING_SETUP_IOPOLL)) == 0);
    CHECK(!fd_open && !queues_mapped && !sqes_mapped);
    if (setup_error != 0) {
        return failure(setup_error);
    }
    indexed = true;
#ifdef IORING_SETUP_NO_SQARRAY
    indexed = (p->flags & IORING_SETUP_NO_SQARRAY) == 0;
#endif
    p->sq_entries = SQ;
    p->features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP;
    p->sq_off.head = offsetof(struct queues, sq_head);
    p->sq_off.tail = offsetof(struct queues, sq_tail);
    p->sq_off.flags = offsetof(struct queues, sq_flags);
    p->sq_off.array = indexed ? ARRAY_OFFSET : 0;
    p->cq_off.head = offsetof(struct queues, cq_head);
    p->cq_off.tail = offsetof(struct queues, cq_tail);
    p->cq_off.cqes = CQ_OFFSET;
    registrations = 0;
    fd_open = true;
    return FD;
}

static long fake_register(unsigned long opcode, const void *arg,
                          unsigned long count)
{
    CHECK(fd_open && queues_mapped && sqes_mapped);
    switch (opcode) {
    case IORING_REGISTER_FILES2:
    case IORING_REGISTER_BUFFERS2: {
        const struct io_uring_rsrc_register *table = arg;
        bool files = opcode == IORING_REGISTER_FILES2;
        int error = files ? files_error : buffers_error;

        CHECK(registrations == (files ? 0u : 1u));
        CHECK(count == sizeof(*table) &&
              table->nr == (files ? FILES : BUFFERS));
        CHECK(table->flags == IORING_RSRC_REGISTER_SPARSE);
        CHECK(table->data == 0 && table->tags == 0);
        ++registrations;
        return error == 0 ? 0 : failure(error);
    }
    case IORING_REGISTER_SYNC_CANCEL: {
        const struct io_uring_sync_cancel_reg *cancel = arg;

        CHECK(queues->sq_head == queues->sq_tail);
        CHECK(count == 1 && cancel->fd == -1);
        CHECK(cancel->flags ==
              (IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL));
        ++cancels;
        if (cancel_stalled) {
            return 1;
        }
        if (cancel_timeouts) {
            /* DEFER_TASKRUN: the request still looks pending until enter
             * lets the kernel run cancellation task work. */
            CHECK(!cancel_needs_flush);
            cancel_needs_flush = true;
            return 3;
        }
        return cancel_error == 0 ? 0 : failure(cancel_error);
    }
    default:
        CHECK(false);
        return -1;
    }
}

static long fake_enter(unsigned long submit, unsigned long want,
                       unsigned long flags, const void *arg, unsigned long size)
{
    uint32_t head = queues->sq_head;

    CHECK(fd_open && registrations == 2 && steps_left > 0);
    const struct enter_step *step = steps++;
    --steps_left;
    CHECK(submit == step->submit);
    CHECK(want == step->want);
    CHECK(submit == queues->sq_tail - head);
    if (want != 0 || submit == 0) {
        CHECK((flags & IORING_ENTER_GETEVENTS) != 0);
    }
    if (step->timeout != 0) {
        const struct io_uring_getevents_arg *events = arg;
        CHECK((flags & IORING_ENTER_EXT_ARG) != 0 && size == sizeof(*events));
        const struct __kernel_timespec *ts =
            (const void *)(uintptr_t)events->ts;
        CHECK(ts->tv_sec == (int64_t)(step->timeout / SECOND));
        CHECK(ts->tv_nsec == (int64_t)(step->timeout % SECOND));
    } else {
        CHECK(arg == NULL && size == 0);
    }
    if (step->result < 0) {
        return failure(-step->result);
    }
    queues->sq_head = head + (uint32_t)step->result;
    if (cancel_needs_flush) {
        CHECK(submit == 0 && want == 0);
        /* The accept raced cancellation and first appears in the drain. */
        post((struct io_uring_cqe){.user_data = 2, .res = 42});
        for (uint64_t id = 3; id <= 5; ++id) {
            post((struct io_uring_cqe){.user_data = id, .res = -ECANCELED});
        }
        cancel_timeouts = false;
        cancel_needs_flush = false;
    }
    return step->result;
}

long __wrap_syscall(long number, ...)
{
    long rc;
    va_list ap;

    va_start(ap, number);
    const unsigned long first = va_arg(ap, unsigned long);
    if (number == SYS_io_uring_setup) {
        rc = fake_setup(first, va_arg(ap, struct io_uring_params *));
    } else if (number == SYS_io_uring_register) {
        CHECK(first == FD);
        const unsigned long opcode = va_arg(ap, unsigned long);
        const void *arg = va_arg(ap, const void *);
        rc = fake_register(opcode, arg, va_arg(ap, unsigned long));
    } else {
        CHECK(number == SYS_io_uring_enter && first == FD);
        const unsigned long submit = va_arg(ap, unsigned long);
        const unsigned long want = va_arg(ap, unsigned long);
        const unsigned long flags = va_arg(ap, unsigned long);
        const void *arg = va_arg(ap, const void *);
        rc = fake_enter(submit, want, flags, arg, va_arg(ap, unsigned long));
    }
    va_end(ap);
    return rc;
}

void *__wrap_mmap(void *addr, size_t length, int prot, int flags, int fd,
                  off_t offset)
{
    CHECK(fd_open && fd == FD && addr == NULL);
    CHECK(prot == (PROT_READ | PROT_WRITE) && (flags & MAP_SHARED));
    if (offset == IORING_OFF_SQ_RING) {
        CHECK(!queues_mapped);
        CHECK(length == ARRAY_OFFSET + (indexed ? SQ * sizeof(uint32_t) : 0));
        queues = calloc(1, length);
        CHECK(queues != NULL);
        atomic_init(&queues->sq_head, UINT32_MAX - 1);
        atomic_init(&queues->sq_tail, UINT32_MAX - 1);
        atomic_init(&queues->cq_head, UINT32_MAX);
        atomic_init(&queues->cq_tail, UINT32_MAX);
        atomic_init(&queues->sq_flags, 0);
        queues_mapped = true;
        return queues;
    }
    CHECK(offset == IORING_OFF_SQES && !sqes_mapped && length == sizeof(sqes));
    if (mmap_error != 0) {
        errno = mmap_error;
        return MAP_FAILED;
    }
    sqes_mapped = true;
    return sqes;
}

int __wrap_munmap(void *addr, size_t length)
{
    if (addr == queues) {
        CHECK(queues_mapped);
        CHECK(length == ARRAY_OFFSET + (indexed ? SQ * sizeof(uint32_t) : 0));
        free(queues);
        queues = NULL;
        queues_mapped = false;
    } else {
        CHECK(addr == sqes && length == sizeof(sqes) && sqes_mapped);
        sqes_mapped = false;
    }
    return 0;
}

int __wrap_close(int fd)
{
    CHECK(fd == FD && fd_open && !queues_mapped && !sqes_mapped);
    fd_open = false;
    return 0;
}

int __wrap_clock_gettime(clockid_t clock, struct timespec *now)
{
    CHECK(clock == CLOCK_MONOTONIC);
    *now = (struct timespec){.tv_sec = (time_t)(clock_now / SECOND),
                             .tv_nsec = (long)(clock_now % SECOND)};
    clock_now += clock_step;
    return 0;
}

void __wrap_vsr_io_ring_prep(struct vsr_io_ring *kit,
                             const struct vsr_io_sqe *record,
                             struct io_uring_sqe *sqe)
{
    CHECK(queues->sq_tail == prep_tail);
    CHECK(sqe == &sqes[(UINT32_MAX - 1 + prepared) % SQ]);
    ++prepared;
    __real_vsr_io_ring_prep(kit, record, sqe);
}

static void check_open_failure(int *setting, int error, bool unavailable)
{
    struct kv_ring *ring = (void *)&queues;
    bool no_ring = !unavailable;

    *setting = error;
    CHECK(kv_ring_open(&ring, FILES, BUFFERS, &no_ring) == -error);
    CHECK(ring == NULL && no_ring == unavailable);
    CHECK(!fd_open && !queues_mapped && !sqes_mapped);
    *setting = 0;
}

static void open_failures(void)
{
    check_open_failure(&setup_error, EPERM, true);
    check_open_failure(&setup_error, ENOSYS, true);
    check_open_failure(&setup_error, EINVAL, false);
    check_open_failure(&mmap_error, ENOMEM, false);
    check_open_failure(&files_error, EPERM, false);
    check_open_failure(&buffers_error, ENOSYS, false);
}

static void enter(struct kv_ring *ring, uint64_t deadline, int result,
                  const struct enter_step *script, size_t count)
{
    steps = script;
    steps_left = count;
    CHECK(kv_ring_enter(ring, deadline) == result);
    CHECK(steps_left == 0);
}

static void check_sqes(uint32_t start, uint32_t end)
{
    for (uint32_t i = start; i < end; ++i) {
        uint32_t slot = (UINT32_MAX - 1 + i) % SQ;
        const struct io_uring_sqe *sqe = &sqes[slot];

        const uint32_t *array =
            (const void *)((const unsigned char *)queues + ARRAY_OFFSET);
        CHECK(!indexed || array[slot] == slot);
        CHECK(sqe->user_data == i + 1);
        CHECK((sqe->flags & IOSQE_IO_LINK) == (i == 0 ? IOSQE_IO_LINK : 0u));
        if (i == 0) {
            CHECK(sqe->opcode == IORING_OP_NOP);
        } else if (i == 1) {
            CHECK(sqe->opcode == IORING_OP_ACCEPT);
        } else {
            CHECK(sqe->opcode == IORING_OP_TIMEOUT);
            const struct __kernel_timespec *ts =
                (const void *)(uintptr_t)sqe->addr;
            CHECK(ts->tv_sec == i && ts->tv_nsec == 123);
        }
    }
}

static void post(struct io_uring_cqe cqe)
{
    uint32_t tail = queues->cq_tail;
    unsigned char *base = (void *)queues;
    struct io_uring_cqe *slot =
        (void *)(base + CQ_OFFSET + (tail % CQ) * sizeof(cqe));

    *slot = cqe;
    queues->cq_tail = tail + 1;
}

static void submit_and_reap(struct kv_ring *ring)
{
    struct vsr_io_sqe records[5];
    struct vsr_io_cqe out[2];

    for (uint32_t i = 0; i < 5; ++i) {
        records[i] = (struct vsr_io_sqe){
            .opcode = VSR_IO_SQE_TIMEOUT,
            .offset = i * SECOND + 123,
            .user_data = i + 1,
        };
    }
    records[0].opcode = VSR_IO_SQE_NOP;
    records[0].flags = VSR_IO_SQE_LINK;
    records[1].opcode = VSR_IO_SQE_ACCEPT;
    CHECK(kv_ring_room(ring) == SQ);
    prep_tail = UINT32_MAX - 1;
    kv_ring_publish(ring, records, 2);
    CHECK(queues->sq_tail == 0 && prepared == 2);
    prep_tail = 0;
    kv_ring_publish(ring, records + 2, 3);
    CHECK(prepared == 5);
    CHECK(queues->sq_tail == 3 && kv_ring_room(ring) == SQ - 5);
    check_sqes(0, 5);
    CHECK(kv_ring_cancel(ring) == -EBUSY && cancels == 0);

    /* No CQE yet; waiting after the short return could block indefinitely. */
    enter(ring, VSR_NO_DEADLINE, 0, &(struct enter_step){5, 0, 2, 0}, 1);
    CHECK(queues->sq_head == 0 && kv_ring_room(ring) == SQ - 3);
    /* The caller can reuse its records, even before all their SQEs are taken. */
    for (uint32_t i = 0; i < 5; ++i) {
        records[i].offset = 0;
    }
    enter(ring, VSR_NO_DEADLINE, 0, &(struct enter_step){3, 0, -EBUSY, 0}, 1);
    enter(ring, 0, 0, &(struct enter_step){3, 0, 3, 0}, 1);
    check_sqes(2, 5);
    CHECK(kv_ring_room(ring) == SQ && prepared == 5);

    /* CQ wraparound, including a full output buffer that must leave the
     * next completion on the ring. Cancellation may race successful I/O. */
    post((struct io_uring_cqe){.user_data = 1, .res = 0});
    enter(ring, VSR_NO_DEADLINE, 0, NULL, 0); /* CQ already visible. */
    cancel_timeouts = true;
    steps = &(struct enter_step){0, 0, 0, 0};
    steps_left = 1;
    CHECK(kv_ring_cancel(ring) == 0 && cancels == 2 && steps_left == 0);
    CHECK(kv_ring_reap(ring, out, 1) == 1 && queues->cq_head == 0);
    CHECK(out[0].user_data == 1 && out[0].result == 0 && out[0].flags == 0);
    CHECK(kv_ring_reap(ring, out, 2) == 2 && queues->cq_head == 2);
    CHECK(out[0].user_data == 2 && out[0].result == 42);
    CHECK(out[1].user_data == 3 && out[1].result == -ECANCELED);
    CHECK(kv_ring_reap(ring, out, 2) == 2 && queues->cq_head == 4);
    CHECK(out[0].user_data == 4 && out[0].result == -ECANCELED);
    CHECK(out[1].user_data == 5 && out[1].result == -ECANCELED);
    CHECK(kv_ring_reap(ring, out, 2) == 0);
}

static void split_chain(struct kv_ring *ring)
{
    const struct vsr_io_sqe linked[] = {
        {.opcode = VSR_IO_SQE_NOP, .flags = VSR_IO_SQE_LINK},
        {.opcode = VSR_IO_SQE_NOP},
    };

    prep_tail = queues->sq_tail;
    kv_ring_publish(ring, linked, 2);
    enter(ring, VSR_NO_DEADLINE, -EIO, &(struct enter_step){2, 0, 1, 0}, 1);
    CHECK(kv_ring_room(ring) == SQ - 1);
    /* The real caller must exit, not resubmit a broken chain. There is no
     * live kernel work here; drain only the scripted queue before close. */
    queues->sq_head = queues->sq_tail;
}

static void waits_and_cancel_errors(struct kv_ring *ring)
{
    enter(ring, 7 * SECOND + 100, 0, NULL, 0); /* Due. */
    enter(ring, 9 * SECOND + 300, 0,
          &(struct enter_step){0, 1, -ETIME, 2 * SECOND + 200}, 1);
    enter(ring, VSR_NO_DEADLINE, 0, &(struct enter_step){0, 1, -EINTR, 0}, 1);
    enter(ring, VSR_NO_DEADLINE, -EINVAL,
          &(struct enter_step){0, 1, -EINVAL, 0}, 1);

    queues->sq_flags = IORING_SQ_CQ_OVERFLOW;
    enter(ring, 0, 0, &(struct enter_step){0, 0, 0, 0}, 1);
    queues->sq_flags = 0;

    cancel_error = ENOENT;
    CHECK(kv_ring_cancel(ring) == 0);
    cancel_error = EINVAL;
    CHECK(kv_ring_cancel(ring) == -EINVAL);

    cancel_stalled = true;
    steps = &(struct enter_step){0, 0, 0, 0};
    steps_left = 1;
    clock_step = SECOND;
    CHECK(kv_ring_cancel(ring) == -ETIME && steps_left == 0);
    clock_step = 0;
    cancel_stalled = false;
}

int main(void)
{
    struct kv_ring *ring = NULL;
    bool no_ring = true;

    open_failures();
    CHECK(kv_ring_open(&ring, FILES, BUFFERS, &no_ring) == 0 && !no_ring);
    CHECK(kv_ring_registrar(ring).ops->update_buffer != NULL);
    CHECK(kv_ring_registrar(ring).ops->submit_and_wait == NULL);
    submit_and_reap(ring);
    waits_and_cancel_errors(ring);
    split_chain(ring);
    kv_ring_close(ring);
    CHECK(!fd_open && !queues_mapped && !sqes_mapped);
    puts("kv ring: startup, queue, wait and cancellation checks passed");
    return 0;
}
