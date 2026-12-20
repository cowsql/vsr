#ifndef TESTS_LIB_URING_EXECUTOR_H
#define TESTS_LIB_URING_EXECUTOR_H

#include "io/uring.h"
#include "vsr-sim.h"

#include <stdalign.h>
#include <stdatomic.h>

/* The owning Linux driver for test workloads, never linked into libvsr. */
struct uring_executor_options {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t file_slots;
    uint32_t buffer_regions;
    uint32_t sqpoll_idle_ms;
    uint32_t sqpoll_cpu; /* UINT32_MAX: unpinned */
    uint32_t napi_busy_poll_us;
    uint32_t reserved;
};

/* Kernel-mapped cursors. The driver publishes whole chains with a release
 * store of SQ tail and acquires SQ head before reusing a slot. */
struct uring_executor_ring {
    int fd;               /* The ring descriptor, or -1. */
    int enter_fd;         /* Registered index of fd for enter/register. */
    uint32_t enter_flags; /* IORING_ENTER_REGISTERED_RING once registered. */
    uint32_t setup;       /* IORING_SETUP_* the ring was created with. */
    uint32_t sq_entries;  /* Power of two. */
    uint32_t sq_mask;
    uint32_t sq_local_tail;     /* SQEs filled; published by a flush. */
    _Atomic uint32_t *sq_head;  /* Kernel: SQEs consumed. */
    _Atomic uint32_t *sq_tail;  /* Ours: SQEs published. */
    _Atomic uint32_t *sq_flags; /* Kernel: NEED_WAKEUP, CQ_OVERFLOW, TASKRUN. */
    struct io_uring_sqe *sqes;  /* The SQE mapping. */
    size_t sqes_size;
    uint32_t cq_entries; /* Power of two. */
    uint32_t cq_mask;
    _Atomic uint32_t *cq_head; /* Ours: CQEs consumed. */
    _Atomic uint32_t *cq_tail; /* Kernel: CQEs posted. */
    struct io_uring_cqe *cqes;
    void *rings; /* The mapping of both rings. */
    size_t rings_size;
    /* Raw syscall by default; refusal tests can interrupt or shorten one enter. */
    int (*enter)(const struct uring_executor_ring *ring, uint32_t to_submit,
                 uint32_t min_complete, uint32_t flags, const void *arg,
                 size_t arg_size);
};

struct uring_executor {
    struct uring_executor_options options;
    struct uring_executor_ring ring;
    struct vsr_io_ring *kit;
    int wake_fd;         /* eventfd written by wake(). */
    uint32_t wake_armed; /* Multishot poll on wake_fd outstanding. */
    int failure; /* Sticky: submit_and_wait returns it and reap stops entering. */
    alignas(max_align_t) unsigned char kit_memory[];
};

/* user_data reserved for the wake poll; never returned by reap. A record
 * carrying it makes submit_and_wait fail with -EINVAL, submitting none. */
#define URING_EXECUTOR_WAKE_USER_DATA UINT64_MAX

/* Caller-supplied, page-aligned storage for the driver and its kit. */
int uring_executor_layout(const struct uring_executor_options *options,
                          struct vsr_io_need *need);
int uring_executor_init(void *memory, size_t size,
                        const struct uring_executor_options *options,
                        struct vsr_io_executor *out);
/* Cancel and close without submitting any more work. On a negative errno
 * do not reuse storage the kernel might still access. Even on success the
 * caller must have seen completion of work that can outlive cancellation
 * (e.g. a zero-copy send awaiting its notification). */
int uring_executor_deinit(struct vsr_io_executor *executor);

#endif /* TESTS_LIB_URING_EXECUTOR_H */
