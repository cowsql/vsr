#ifndef VSR_IO_URING_H
#define VSR_IO_URING_H

#include "vsr-io.h"

/* The kernel's io_uring UAPI, vendored under src/io/uapi (its README says
 * where it comes from). It uses two extensions -Wpedantic reports: the
 * empty struct of __DECLARE_FLEX_ARRAY and an enumerator above INT_MAX.
 * The system's <linux/types.h> brings <linux/stddef.h>, which defines
 * __DECLARE_FLEX_ARRAY only from Linux 5.16's headers: an older
 * linux-libc-dev gets the kernel's own definition from here, so the build
 * does not depend on that package's version. */
#include <linux/types.h>
#ifndef __DECLARE_FLEX_ARRAY
#define __DECLARE_FLEX_ARRAY(TYPE, NAME)                                       \
    struct {                                                                   \
        struct {                                                               \
        } __empty_##NAME;                                                      \
        TYPE NAME[];                                                           \
    }
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "io/uapi/io_uring.h"
#pragma GCC diagnostic pop

#include <stdbool.h>
#include <stdint.h>

/* Implementation state for the borrowed-ring kit (docs/design/io/uring.md).
 * It translates records and registers buffers on the caller's ordinary fd;
 * it does not allocate, submit, wait or own the ring. */
struct vsr_io_ring_region {
    void *base;
    size_t size;
};

struct vsr_io_ring_group {
    void *ring_memory;
    uint32_t entries; /* Power of two. */
    uint32_t flags;
    uint32_t tail; /* Ring tail (16-bit kernel index, kept mod 65536). */
    uint32_t head; /* Kernel head as last read (16-bit). */
    uint16_t group;
    uint16_t registered;
};

/* A pending DIRECT record naming its slot: its completion reports it. */
struct vsr_io_ring_direct {
    uint64_t user_data;
    int32_t slot; /* -1: entry free. */
    uint32_t reserved;
};

/* Translation and registration state. No queue cursors or ring ownership. */
struct vsr_io_ring {
    int register_fd;
    struct io_uring_sqe *sqes;
    uint32_t sq_entries;
    uint32_t files_registered;   /* Registered file table size; 0 none. */
    uint32_t buffers_registered; /* Registered buffer table size; 0 none. */
    struct vsr_io_ring_region *buffers; /* [buffer_regions] as sized. */
    struct vsr_io_ring_group *groups;   /* [VSR_IO_RING_GROUPS], by group id. */
    struct vsr_io_ring_direct *directs; /* [directs_capacity] */
    uint32_t directs_capacity;
    uint32_t directs_count;
    /* Per-SQE-slot tables [sq_entries], indexed by address in sqes. The
     * kernel reads the timespec of TIMEOUT or TIMEOUT_UPDATE and the msghdr
     * of vectored fixed-buffer SENDMSG_ZC when it consumes the SQE. */
    struct __kernel_timespec *timespecs;
    struct msghdr *msghdrs;
};

#define VSR_IO_RING_GROUPS 8u

/* The test driver needs the same provision operation before submitting its
 * batch, and injects errors for invalid chain placements that prep, which
 * sees just one record, cannot check. */
int vsr_io_ring_provide(struct vsr_io_ring *kit, uint16_t group,
                        const struct vsr_io_buffer *buffers, uint32_t count);
void vsr_io_ring_inject_result(struct io_uring_sqe *sqe,
                               const struct vsr_io_sqe *record, int result,
                               bool link);

#endif /* VSR_IO_URING_H */
