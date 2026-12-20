/* The GNU declarations (statx, AT_FDCWD, syscall) precede every system
 * header. */
#define _GNU_SOURCE
#include "config.h"

#include "io/uring.h"

#include "checked.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

/* Records hand vectors to the kernel as they are. */
_Static_assert(sizeof(struct vsr_io_vec) == sizeof(struct iovec),
               "vsr_io_vec must match struct iovec");
_Static_assert(offsetof(struct vsr_io_vec, base) ==
                   offsetof(struct iovec, iov_base),
               "vsr_io_vec.base must match iov_base");
_Static_assert(offsetof(struct vsr_io_vec, length) ==
                   offsetof(struct iovec, iov_len),
               "vsr_io_vec.length must match iov_len");
_Static_assert(sizeof(struct io_uring_sqe) == 64, "64-byte SQEs");
_Static_assert(sizeof(struct io_uring_cqe) == 16, "16-byte CQEs");
_Static_assert(sizeof(struct io_uring_buf) == 16, "16-byte buffer entries");
/* The kernel's ABI as this file uses it: a refreshed UAPI header must
 * declare these layouts unchanged (src/io/uapi/README.md). */
#define ABI_AT(type, field, offset)                                            \
    _Static_assert(offsetof(struct type, field) == (offset),                   \
                   #type "." #field " at " #offset)
ABI_AT(io_uring_sqe, opcode, 0);
ABI_AT(io_uring_sqe, flags, 1);
ABI_AT(io_uring_sqe, ioprio, 2);
ABI_AT(io_uring_sqe, fd, 4);
ABI_AT(io_uring_sqe, off, 8);
ABI_AT(io_uring_sqe, cmd_op, 8);
ABI_AT(io_uring_sqe, addr, 16);
ABI_AT(io_uring_sqe, level, 16);
ABI_AT(io_uring_sqe, optname, 20);
ABI_AT(io_uring_sqe, len, 24);
ABI_AT(io_uring_sqe, rw_flags, 28);
ABI_AT(io_uring_sqe, msg_flags, 28);
ABI_AT(io_uring_sqe, nop_flags, 28);
ABI_AT(io_uring_sqe, user_data, 32);
ABI_AT(io_uring_sqe, buf_index, 40);
ABI_AT(io_uring_sqe, buf_group, 40);
ABI_AT(io_uring_sqe, file_index, 44);
ABI_AT(io_uring_sqe, optlen, 44);
ABI_AT(io_uring_sqe, optval, 48);
ABI_AT(io_uring_rsrc_update2, tags, 16);
ABI_AT(io_uring_rsrc_update2, nr, 24);
ABI_AT(io_uring_buf_reg, flags, 14);
ABI_AT(io_uring_buf_status, head, 4);
/* GETDENTS hands getdents64's entries to the caller as they are. */
ABI_AT(vsr_io_dirent, inode, 0);
ABI_AT(vsr_io_dirent, position, 8);
ABI_AT(vsr_io_dirent, length, 16);
ABI_AT(vsr_io_dirent, type, 18);
ABI_AT(vsr_io_dirent, name, 19);
#undef ABI_AT
_Static_assert(sizeof(struct io_uring_rsrc_update2) == 32 &&
                   sizeof(struct io_uring_buf_reg) == 40 &&
                   sizeof(struct io_uring_buf_status) == 40 &&
                   sizeof(struct __kernel_timespec) == 16,
               "translation and registration keep the kernel's sizes");
_Static_assert(sizeof(_Atomic uint16_t) == sizeof(uint16_t),
               "the buffer-ring tail is addressed as an atomic in place");

#define NS_PER_SEC UINT64_C(1000000000)
#define MAX_SQ_ENTRIES 32768u         /* IORING_MAX_ENTRIES */
#define MAX_CQ_ENTRIES 65536u         /* IORING_MAX_CQ_ENTRIES */
#define MAX_FILE_SLOTS (1u << 20)     /* IORING_MAX_FIXED_FILES */
#define MAX_BUFFER_REGIONS (1u << 14) /* IORING_MAX_REG_BUFFERS */
#define MAX_RING_ENTRIES 32768u       /* Provided-buffer ring entries. */
#define MAX_VECTORS 1024u             /* UIO_MAXIOV */
/* A register call of this kind takes the argument's size as nr_args. */
#define REGISTER_SIZED(type) ((unsigned)sizeof(type))

enum {
    RECORD_FLAGS = VSR_IO_SQE_LINK | VSR_IO_SQE_FIXED_FILE |
                   VSR_IO_SQE_FIXED_BUFFER | VSR_IO_SQE_BUFFER_SELECT |
                   VSR_IO_SQE_SKIP_SUCCESS | VSR_IO_SQE_DIRECT
};

/* Entry 0 of a provided-buffer ring doubles as its header: the kernel's
 * struct io_uring_buf_ring overlays the tail on that entry's resv field.
 * This is the same overlay with the tail as an atomic, stored with release
 * ordering so the entries written before it are visible to the kernel. */
struct buf_ring_header {
    uint64_t reserved1;
    uint32_t reserved2;
    uint16_t reserved3;
    _Atomic uint16_t tail;
};
_Static_assert(sizeof(struct buf_ring_header) == sizeof(struct io_uring_buf),
               "buffer ring header must overlay entry 0");
_Static_assert(offsetof(struct buf_ring_header, tail) ==
                   offsetof(struct io_uring_buf_ring, tail),
               "buffer ring tail must overlay the kernel's");

/* The msghdr's iovec pointer is not const, though the vectors are never
 * written; the conversion reads the pointer back through a union rather
 * than a cast that drops the qualifier. */
static struct iovec *vectors_of(const void *pointer)
{
    union {
        const void *in;
        struct iovec *out;
    } convert;

    convert.in = pointer;
    return convert.out;
}

static uint64_t as_u64(const void *pointer)
{
    return (uint64_t)(uintptr_t)pointer;
}

static void to_timespec(uint64_t ns, struct __kernel_timespec *ts)
{
    ts->tv_sec = (int64_t)(ns / NS_PER_SEC);
    ts->tv_nsec = (int64_t)(ns % NS_PER_SEC);
}

static bool is_pow2(uint32_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

/* ------------------------------------------------------------------------
 * Syscalls
 * --------------------------------------------------------------------- */

static int kit_register(const struct vsr_io_ring *kit, unsigned opcode,
                        const void *arg, unsigned nr_args)
{
    long rc = syscall(__NR_io_uring_register, (unsigned long)kit->register_fd,
                      (unsigned long)opcode, arg, (unsigned long)nr_args);

    return rc < 0 ? -errno : (int)rc;
}

/* ------------------------------------------------------------------------
 * Layout
 * --------------------------------------------------------------------- */

struct table_plan {
    size_t buffers;
    size_t groups;
    size_t directs;
    size_t timespecs;
    size_t msghdrs;
    size_t total;
};

static size_t page_size(void)
{
    long page = sysconf(_SC_PAGESIZE);

    if (page <= 0 || ((unsigned long)page & ((unsigned long)page - 1)) != 0) {
        return 4096;
    }
    return (size_t)page;
}

static bool align_up(size_t value, size_t alignment, size_t *out)
{
    size_t sum;

    if (!vsr_size_add(value, alignment - 1, &sum)) {
        return false;
    }
    *out = sum & ~(alignment - 1);
    return true;
}

/* Reserves count * size bytes aligned to `alignment` at *offset. */
static bool reserve(size_t *offset, size_t count, size_t size, size_t alignment,
                    size_t *at)
{
    size_t bytes;

    if (!align_up(*offset, alignment, at) ||
        !vsr_size_mul(count, size, &bytes) ||
        !vsr_size_add(*at, bytes, offset)) {
        return false;
    }
    return true;
}

static bool counts_fit(uint32_t sq_entries, uint32_t cq_entries,
                       uint32_t file_slots, uint32_t buffer_regions)
{
    return sq_entries <= MAX_SQ_ENTRIES && cq_entries <= MAX_CQ_ENTRIES &&
           file_slots <= MAX_FILE_SLOTS && buffer_regions <= MAX_BUFFER_REGIONS;
}

static int plan_tables(size_t offset, uint32_t sq_entries, uint32_t cq_entries,
                       uint32_t buffer_regions, struct table_plan *out)
{
    if (!reserve(&offset, buffer_regions, sizeof(struct vsr_io_ring_region),
                 alignof(struct vsr_io_ring_region), &out->buffers) ||
        !reserve(&offset, VSR_IO_RING_GROUPS, sizeof(struct vsr_io_ring_group),
                 alignof(struct vsr_io_ring_group), &out->groups) ||
        !reserve(&offset, cq_entries, sizeof(struct vsr_io_ring_direct),
                 alignof(struct vsr_io_ring_direct), &out->directs) ||
        !reserve(&offset, sq_entries, sizeof(struct __kernel_timespec),
                 alignof(struct __kernel_timespec), &out->timespecs) ||
        !reserve(&offset, sq_entries, sizeof(struct msghdr),
                 alignof(struct msghdr), &out->msghdrs)) {
        return VSR_ELIMIT;
    }
    out->total = offset;
    return VSR_OK;
}

/* Init supplies zeroed storage; -1 marks an unused DIRECT slot. */
static void bind_tables(struct vsr_io_ring *kit, unsigned char *base,
                        const struct table_plan *tables, uint32_t sq_entries,
                        uint32_t cq_entries)
{
    kit->buffers = (void *)(base + tables->buffers);
    kit->groups = (void *)(base + tables->groups);
    kit->directs = (void *)(base + tables->directs);
    kit->directs_capacity = cq_entries;
    for (uint32_t i = 0; i < cq_entries; ++i) {
        kit->directs[i].slot = -1;
    }
    kit->timespecs = (void *)(base + tables->timespecs);
    kit->msghdrs = (void *)(base + tables->msghdrs);
    kit->sq_entries = sq_entries;
}

static int plan_kit(const struct vsr_io_ring_options *options,
                    struct table_plan *out)
{
    if (options == NULL || options->sq_entries == 0 ||
        options->cq_entries == 0) {
        return VSR_EINVAL;
    }
    if (!counts_fit(options->sq_entries, options->cq_entries,
                    options->file_slots, options->buffer_regions)) {
        return VSR_ELIMIT;
    }
    return plan_tables(sizeof(struct vsr_io_ring), options->sq_entries,
                       options->cq_entries, options->buffer_regions, out);
}

int vsr_io_ring_layout(const struct vsr_io_ring_options *options,
                       struct vsr_io_need *need)
{
    struct table_plan tables;
    int rc;

    if (need == NULL) {
        return VSR_EINVAL;
    }
    rc = plan_kit(options, &tables);
    if (rc != VSR_OK) {
        return rc;
    }
    need->size = tables.total;
    need->alignment = alignof(max_align_t);
    return VSR_OK;
}

int vsr_io_ring_init(void *memory, size_t size,
                     const struct vsr_io_ring_options *options,
                     struct vsr_io_ring **out)
{
    struct table_plan tables;
    struct vsr_io_ring *kit = memory;
    int rc = plan_kit(options, &tables);

    if (rc != VSR_OK) {
        return rc;
    }
    if (kit == NULL || out == NULL || options->ring_fd < 0 ||
        options->sqes == NULL ||
        (uintptr_t)options->sqes % alignof(struct io_uring_sqe) != 0 ||
        (uintptr_t)kit % alignof(max_align_t) != 0 || size < tables.total) {
        return VSR_EINVAL;
    }
    memset(memory, 0, tables.total);
    kit->register_fd = options->ring_fd;
    kit->sqes = options->sqes;
    kit->files_registered = options->file_slots;
    kit->buffers_registered = options->buffer_regions;
    bind_tables(kit, memory, &tables, options->sq_entries, options->cq_entries);
    *out = kit;
    return VSR_OK;
}

/* ------------------------------------------------------------------------
 * Record -> SQE
 * --------------------------------------------------------------------- */

static bool region_contains(const struct vsr_io_ring *kit, uint16_t index,
                            const void *addr, size_t length)
{
    const struct vsr_io_ring_region *region;
    uintptr_t at = (uintptr_t)addr;
    uintptr_t base;

    if (index >= kit->buffers_registered || kit->buffers == NULL) {
        return false;
    }
    region = &kit->buffers[index];
    if (region->base == NULL) {
        return false;
    }
    base = (uintptr_t)region->base;
    if (at < base || at - base > region->size) {
        return false;
    }
    return length <= region->size - (size_t)(at - base);
}

static int check_region(const struct vsr_io_ring *kit,
                        const struct vsr_io_sqe *record)
{
    return region_contains(kit, record->buffer_index, record->addr,
                           record->length)
               ? 0
               : -EFAULT;
}

static int check_vectors(const struct vsr_io_ring *kit,
                         const struct vsr_io_sqe *record)
{
    const struct vsr_io_vec *vecs = record->addr;

    if (record->length > MAX_VECTORS) {
        return -EINVAL;
    }
    if (record->length > 0 && vecs == NULL) {
        return -EFAULT;
    }
    for (uint32_t i = 0; i < record->length; ++i) {
        if (!region_contains(kit, record->buffer_index, vecs[i].base,
                             vecs[i].length)) {
            return -EFAULT;
        }
    }
    return 0;
}

/* Prep takes the final slot in this array, which owns the auxiliaries. */
static uint32_t slot_of(const struct vsr_io_ring *kit,
                        const struct io_uring_sqe *sqe)
{
    return (uint32_t)(sqe - kit->sqes);
}

static struct __kernel_timespec *timespec_for(struct vsr_io_ring *kit,
                                              const struct io_uring_sqe *sqe)
{
    if (kit->timespecs == NULL || kit->sq_entries == 0) {
        return NULL;
    }
    return &kit->timespecs[slot_of(kit, sqe)];
}

static struct msghdr *msghdr_for(struct vsr_io_ring *kit,
                                 const struct io_uring_sqe *sqe)
{
    if (kit->msghdrs == NULL || kit->sq_entries == 0) {
        return NULL;
    }
    return &kit->msghdrs[slot_of(kit, sqe)];
}

static int remember_direct(struct vsr_io_ring *kit, uint64_t user_data,
                           int32_t slot)
{
    if (kit->directs == NULL || kit->directs_count >= kit->directs_capacity) {
        return -EAGAIN;
    }
    for (uint32_t i = 0; i < kit->directs_capacity; ++i) {
        if (kit->directs[i].slot < 0) {
            kit->directs[i].user_data = user_data;
            kit->directs[i].slot = slot;
            kit->directs_count++;
            return 0;
        }
    }
    return -EAGAIN;
}

/* The target slot of a DIRECT record, or -EINVAL. */
static int direct_slot(const struct vsr_io_sqe *record, unsigned *slot)
{
    if (record->fd2 == VSR_IO_SLOT_ALLOC) {
        *slot = IORING_FILE_INDEX_ALLOC;
        return 0;
    }
    if (record->fd2 < 0) {
        return -EINVAL;
    }
    *slot = (unsigned)record->fd2;
    return 0;
}

static bool uses_fixed_buffer(uint8_t opcode)
{
    return opcode == VSR_IO_SQE_READ || opcode == VSR_IO_SQE_WRITE ||
           opcode == VSR_IO_SQE_READV || opcode == VSR_IO_SQE_WRITEV ||
           opcode == VSR_IO_SQE_RECV || opcode == VSR_IO_SQE_SEND;
}

static bool uses_direct(uint8_t opcode)
{
    return opcode == VSR_IO_SQE_OPENAT || opcode == VSR_IO_SQE_SOCKET ||
           opcode == VSR_IO_SQE_ACCEPT;
}

/* The common SQE fields; the SQE is zero before. */
static void fill(struct io_uring_sqe *sqe, uint8_t opcode, int32_t fd,
                 const void *addr, uint32_t len, uint64_t off)
{
    sqe->opcode = opcode;
    sqe->fd = fd;
    sqe->off = off;
    sqe->addr = as_u64(addr);
    sqe->len = len;
}

/* The direct-descriptor target: the kernel takes the slot plus one, with
 * 0 meaning none, so IORING_FILE_INDEX_ALLOC stands for itself. */
static void fill_direct(struct io_uring_sqe *sqe, unsigned slot)
{
    sqe->file_index = slot == IORING_FILE_INDEX_ALLOC ? slot : slot + 1;
}

static int translate_recv(const struct vsr_io_ring *kit,
                          const struct vsr_io_sqe *record,
                          struct io_uring_sqe *sqe, unsigned *sqe_flags)
{
    uint32_t known = VSR_IO_RECV_MULTISHOT | VSR_IO_RECV_PEEK;
    bool multishot = (record->op_flags & VSR_IO_RECV_MULTISHOT) != 0;
    bool select = (record->flags & VSR_IO_SQE_BUFFER_SELECT) != 0;
    uint32_t msg_flags = 0;

    if ((record->op_flags & ~known) != 0) {
        return -EINVAL;
    }
    if (record->op_flags & VSR_IO_RECV_PEEK) {
        msg_flags |= MSG_PEEK;
    }
    if (multishot) {
        /* The kernel's multishot receive always selects buffers. */
        if (!select || (record->flags & VSR_IO_SQE_SKIP_SUCCESS)) {
            return -EINVAL;
        }
        fill(sqe, IORING_OP_RECV, record->fd, NULL, record->length, 0);
        sqe->ioprio |= IORING_RECV_MULTISHOT;
    } else if (select) {
        fill(sqe, IORING_OP_RECV, record->fd, NULL, record->length, 0);
    } else {
        if (record->flags & VSR_IO_SQE_FIXED_BUFFER) {
            int rc = check_region(kit, record);

            if (rc != 0) {
                return rc;
            }
        }
        if (record->flags & VSR_IO_SQE_LINK) {
            msg_flags |= MSG_WAITALL;
        }
        fill(sqe, IORING_OP_RECV, record->fd, record->addr, record->length, 0);
    }
    sqe->msg_flags = msg_flags;
    if (select) {
        /* POLL_FIRST: the buffer is selected at a delivery, so an empty
         * ring is -ENOBUFS then and never at arming
         * (decisions/executor-conformance-cases). */
        *sqe_flags |= IOSQE_BUFFER_SELECT;
        sqe->buf_group = record->buffer_group;
        sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
    }
    return 0;
}

static int translate_send(struct vsr_io_ring *kit,
                          const struct vsr_io_sqe *record,
                          struct io_uring_sqe *sqe)
{
    uint32_t known = VSR_IO_SEND_ZERO_COPY | VSR_IO_SEND_VECTORED;
    bool zero_copy = (record->op_flags & VSR_IO_SEND_ZERO_COPY) != 0;
    bool vectored = (record->op_flags & VSR_IO_SEND_VECTORED) != 0;
    bool fixed = (record->flags & VSR_IO_SQE_FIXED_BUFFER) != 0;
    uint32_t msg_flags = MSG_NOSIGNAL;

    if ((record->op_flags & ~known) != 0) {
        return -EINVAL;
    }
    if (vectored && record->length > MAX_VECTORS) {
        return -EINVAL;
    }
    if (record->flags & VSR_IO_SQE_LINK) {
        msg_flags |= MSG_WAITALL;
    }
    if (zero_copy) {
        if (record->flags & VSR_IO_SQE_SKIP_SUCCESS) {
            return -EINVAL;
        }
        /* The range check is the kernel's here: its -EFAULT comes with the
         * NOTIF completion the contract promises after a failed send. */
        if (fixed && vectored) {
            /* SENDMSG_ZC over a registered region: the msghdr names the
             * vectors and lives in the per-slot table
             * (decisions/io-uring-baseline). */
            struct msghdr *msg = msghdr_for(kit, sqe);

            if (msg == NULL) {
                return -EINVAL;
            }
            memset(msg, 0, sizeof(*msg));
            msg->msg_iov = vectors_of(record->addr);
            msg->msg_iovlen = record->length;
            fill(sqe, IORING_OP_SENDMSG_ZC, record->fd, msg, 1, 0);
            sqe->ioprio |= IORING_RECVSEND_FIXED_BUF;
            sqe->buf_index = record->buffer_index;
        } else {
            fill(sqe, IORING_OP_SEND_ZC, record->fd, record->addr,
                 record->length, 0);
            if (fixed) {
                sqe->ioprio |= IORING_RECVSEND_FIXED_BUF;
                sqe->buf_index = record->buffer_index;
            }
            if (vectored) {
                sqe->ioprio |= IORING_SEND_VECTORIZED;
            }
        }
        sqe->msg_flags = msg_flags;
        return 0;
    }
    if (fixed) {
        int rc =
            vectored ? check_vectors(kit, record) : check_region(kit, record);

        if (rc != 0) {
            return rc;
        }
    }
    fill(sqe, IORING_OP_SEND, record->fd, record->addr, record->length, 0);
    sqe->msg_flags = msg_flags;
    if (vectored) {
        sqe->ioprio |= IORING_SEND_VECTORIZED;
    }
    return 0;
}

static int translate_timeout(struct vsr_io_ring *kit,
                             const struct vsr_io_sqe *record,
                             struct io_uring_sqe *sqe)
{
    struct __kernel_timespec *ts = timespec_for(kit, sqe);
    uint32_t flags = 0;

    if ((record->op_flags & ~(uint32_t)VSR_IO_TIMEOUT_ABSOLUTE) != 0 ||
        ts == NULL) {
        return -EINVAL;
    }
    if (record->op_flags & VSR_IO_TIMEOUT_ABSOLUTE) {
        flags |= IORING_TIMEOUT_ABS; /* CLOCK_MONOTONIC, the executor's. */
    }
    to_timespec(record->offset, ts);
    if (record->opcode == VSR_IO_SQE_TIMEOUT) {
        /* len is the completion count (1: none), off the count field. */
        fill(sqe, IORING_OP_TIMEOUT, -1, ts, 1, 0);
    } else {
        const uint64_t *target = record->addr2;

        if (target == NULL) {
            return -EINVAL;
        }
        /* addr is the target's user_data, addr2 the new timespec. */
        fill(sqe, IORING_OP_TIMEOUT_REMOVE, -1, NULL, 0, as_u64(ts));
        sqe->addr = *target;
        flags |= IORING_TIMEOUT_UPDATE;
    }
    sqe->timeout_flags = flags;
    return 0;
}

static int translate_cancel(const struct vsr_io_sqe *record,
                            struct io_uring_sqe *sqe)
{
    uint32_t known = VSR_IO_CANCEL_BY_FD | VSR_IO_CANCEL_ALL;
    uint32_t flags = 0;

    if ((record->op_flags & ~known) != 0) {
        return -EINVAL;
    }
    if (record->op_flags & VSR_IO_CANCEL_ALL) {
        flags |= IORING_ASYNC_CANCEL_ALL;
    }
    if (record->op_flags & VSR_IO_CANCEL_BY_FD) {
        flags |= IORING_ASYNC_CANCEL_FD;
        if (record->flags & VSR_IO_SQE_FIXED_FILE) {
            flags |= IORING_ASYNC_CANCEL_FD_FIXED;
        }
        fill(sqe, IORING_OP_ASYNC_CANCEL, record->fd, NULL, 0, 0);
    } else {
        fill(sqe, IORING_OP_ASYNC_CANCEL, -1, NULL, 0, 0);
        sqe->addr = record->offset; /* The target's user_data. */
    }
    sqe->cancel_flags = flags;
    return 0;
}

static int translate_socket(const struct vsr_io_sqe *record,
                            struct io_uring_sqe *sqe, bool direct,
                            unsigned slot)
{
    if (record->offset > INT_MAX || record->length > INT_MAX) {
        return -EINVAL;
    }
    /* fd is the domain, off the type, len the protocol. */
    fill(sqe, IORING_OP_SOCKET, (int32_t)record->length, NULL,
         (uint32_t)record->offset, record->op_flags);
    if (direct) {
        fill_direct(sqe, slot);
    }
    return 0;
}

static int translate_accept(const struct vsr_io_sqe *record,
                            struct io_uring_sqe *sqe, bool direct,
                            unsigned slot)
{
    bool multishot = (record->op_flags & VSR_IO_ACCEPT_MULTISHOT) != 0;

    if ((record->op_flags & ~(uint32_t)VSR_IO_ACCEPT_MULTISHOT) != 0) {
        return -EINVAL;
    }
    /* The kernel's multishot accept allocates slots only. */
    if (multishot && ((record->flags & VSR_IO_SQE_SKIP_SUCCESS) ||
                      (direct && slot != IORING_FILE_INDEX_ALLOC))) {
        return -EINVAL;
    }
    fill(sqe, IORING_OP_ACCEPT, record->fd, NULL, 0, 0);
    /* A direct descriptor is close-on-exec by nature. */
    sqe->accept_flags = direct ? 0 : SOCK_CLOEXEC;
    if (multishot) {
        sqe->ioprio |= IORING_ACCEPT_MULTISHOT;
    }
    if (direct) {
        fill_direct(sqe, slot);
    }
    return 0;
}

static int translate_sockopt(const struct vsr_io_sqe *record,
                             struct io_uring_sqe *sqe)
{
    if (record->length > INT_MAX) {
        return -EINVAL;
    }
    /* The kernel's socket command serves GETSOCKOPT at SOL_SOCKET only;
     * the contract makes every other level -EOPNOTSUPP on both executors
     * (decisions/executor-conformance-cases), so it is refused here rather than
     * by the kernel. */
    if (record->opcode == VSR_IO_SQE_GETSOCKOPT &&
        (record->op_flags >> 16) != SOL_SOCKET) {
        return -EOPNOTSUPP;
    }
    sqe->opcode = IORING_OP_URING_CMD;
    sqe->fd = record->fd;
    sqe->cmd_op = record->opcode == VSR_IO_SQE_SETSOCKOPT
                      ? SOCKET_URING_OP_SETSOCKOPT
                      : SOCKET_URING_OP_GETSOCKOPT;
    sqe->level = record->op_flags >> 16;
    sqe->optname = record->op_flags & 0xffffu;
    sqe->optval = as_u64(record->addr);
    sqe->optlen = record->length;
    return 0;
}

static int translate(struct vsr_io_ring *kit, const struct vsr_io_sqe *record,
                     struct io_uring_sqe *sqe)
{
    uint8_t flags = record->flags;
    bool fixed = (flags & VSR_IO_SQE_FIXED_BUFFER) != 0;
    bool direct = (flags & VSR_IO_SQE_DIRECT) != 0;
    unsigned sqe_flags = 0;
    unsigned slot = 0;
    bool remember = false;
    int rc = 0;

    memset(sqe, 0, sizeof(*sqe));
    if ((flags & ~(unsigned)RECORD_FLAGS) != 0 ||
        ((flags & VSR_IO_SQE_BUFFER_SELECT) &&
         record->opcode != VSR_IO_SQE_RECV) ||
        (fixed && !uses_fixed_buffer(record->opcode)) ||
        (fixed && (flags & VSR_IO_SQE_BUFFER_SELECT)) ||
        (direct && !uses_direct(record->opcode))) {
        return -EINVAL;
    }
    if (direct) {
        rc = direct_slot(record, &slot);
        if (rc != 0) {
            return rc;
        }
        remember = slot != IORING_FILE_INDEX_ALLOC &&
                   !(flags & VSR_IO_SQE_SKIP_SUCCESS);
    }
    if (flags & VSR_IO_SQE_LINK) {
        sqe_flags |= IOSQE_IO_LINK;
    }
    if (flags & VSR_IO_SQE_SKIP_SUCCESS) {
        sqe_flags |= IOSQE_CQE_SKIP_SUCCESS;
    }
    if ((flags & VSR_IO_SQE_FIXED_FILE) && record->opcode != VSR_IO_SQE_CLOSE &&
        record->opcode != VSR_IO_SQE_CANCEL) {
        sqe_flags |= IOSQE_FIXED_FILE;
    }

    switch ((enum vsr_io_sqe_opcode)record->opcode) {
    case VSR_IO_SQE_NOP:
        fill(sqe, IORING_OP_NOP, -1, NULL, 0, 0);
        break;
    case VSR_IO_SQE_READ:
    case VSR_IO_SQE_WRITE: {
        bool read = record->opcode == VSR_IO_SQE_READ;

        if (fixed) {
            rc = check_region(kit, record);
            if (rc == 0) {
                fill(sqe, read ? IORING_OP_READ_FIXED : IORING_OP_WRITE_FIXED,
                     record->fd, record->addr, record->length, record->offset);
                sqe->buf_index = record->buffer_index;
            }
        } else {
            fill(sqe, read ? IORING_OP_READ : IORING_OP_WRITE, record->fd,
                 record->addr, record->length, record->offset);
        }
        break;
    }
    case VSR_IO_SQE_READV:
    case VSR_IO_SQE_WRITEV: {
        bool read = record->opcode == VSR_IO_SQE_READV;

        if (record->length > MAX_VECTORS) {
            rc = -EINVAL;
        } else if (fixed) {
            rc = check_vectors(kit, record);
            if (rc == 0) {
                fill(sqe, read ? IORING_OP_READV_FIXED : IORING_OP_WRITEV_FIXED,
                     record->fd, record->addr, record->length, record->offset);
                sqe->buf_index = record->buffer_index;
            }
        } else {
            fill(sqe, read ? IORING_OP_READV : IORING_OP_WRITEV, record->fd,
                 record->addr, record->length, record->offset);
        }
        break;
    }
    case VSR_IO_SQE_FSYNC:
        if ((record->op_flags & ~(uint32_t)VSR_IO_FSYNC_DATASYNC) != 0) {
            rc = -EINVAL;
        } else {
            fill(sqe, IORING_OP_FSYNC, record->fd, NULL, 0, 0);
            sqe->fsync_flags = (record->op_flags & VSR_IO_FSYNC_DATASYNC)
                                   ? IORING_FSYNC_DATASYNC
                                   : 0;
        }
        break;
    case VSR_IO_SQE_FALLOCATE:
        /* len is the mode, addr the length. */
        fill(sqe, IORING_OP_FALLOCATE, record->fd, NULL, record->op_flags,
             record->offset);
        sqe->addr = record->length;
        break;
    case VSR_IO_SQE_OPENAT:
        /* len is the mode. */
        fill(sqe, IORING_OP_OPENAT, record->fd, record->addr, record->length,
             0);
        sqe->open_flags = record->op_flags;
        if (direct) {
            /* A direct descriptor is close-on-exec by nature: the kernel
             * refuses O_CLOEXEC with a slot (-EINVAL), as SOCK_CLOEXEC on
             * a direct accept. */
            sqe->open_flags &= ~(uint32_t)O_CLOEXEC;
            fill_direct(sqe, slot);
        }
        break;
    case VSR_IO_SQE_CLOSE:
        if (flags & VSR_IO_SQE_FIXED_FILE) {
            if (record->fd < 0) {
                rc = -EBADF;
            } else {
                fill(sqe, IORING_OP_CLOSE, 0, NULL, 0, 0);
                fill_direct(sqe, (unsigned)record->fd);
            }
        } else {
            fill(sqe, IORING_OP_CLOSE, record->fd, NULL, 0, 0);
        }
        break;
    case VSR_IO_SQE_RENAMEAT:
        /* len is the new directory descriptor, off the new path. */
        fill(sqe, IORING_OP_RENAMEAT, record->fd, record->addr,
             (uint32_t)record->fd, as_u64(record->addr2));
        sqe->rename_flags = record->op_flags;
        break;
    case VSR_IO_SQE_UNLINKAT:
        fill(sqe, IORING_OP_UNLINKAT, record->fd, record->addr, 0, 0);
        sqe->unlink_flags = record->op_flags;
        break;
    case VSR_IO_SQE_MKDIRAT:
        fill(sqe, IORING_OP_MKDIRAT, record->fd, record->addr, record->length,
             0);
        break;
    case VSR_IO_SQE_STATX:
        /* len is the mask, off the statx buffer. */
        fill(sqe, IORING_OP_STATX, record->fd, record->addr, record->length,
             as_u64(record->addr2));
        sqe->statx_flags = record->op_flags;
        break;
    case VSR_IO_SQE_SOCKET:
        rc = translate_socket(record, sqe, direct, slot);
        break;
    case VSR_IO_SQE_CONNECT:
    case VSR_IO_SQE_BIND:
        /* off is the address length. */
        fill(sqe,
             record->opcode == VSR_IO_SQE_CONNECT ? IORING_OP_CONNECT
                                                  : IORING_OP_BIND,
             record->fd, record->addr, 0, record->length);
        break;
    case VSR_IO_SQE_LISTEN:
        if (record->length > INT_MAX) {
            rc = -EINVAL;
        } else {
            fill(sqe, IORING_OP_LISTEN, record->fd, NULL, record->length, 0);
        }
        break;
    case VSR_IO_SQE_ACCEPT:
        rc = translate_accept(record, sqe, direct, slot);
        break;
    case VSR_IO_SQE_RECV:
        rc = translate_recv(kit, record, sqe, &sqe_flags);
        break;
    case VSR_IO_SQE_SEND:
        rc = translate_send(kit, record, sqe);
        break;
    case VSR_IO_SQE_SHUTDOWN:
        if (record->length > INT_MAX) {
            rc = -EINVAL;
        } else {
            fill(sqe, IORING_OP_SHUTDOWN, record->fd, NULL, record->length, 0);
        }
        break;
    case VSR_IO_SQE_SETSOCKOPT:
    case VSR_IO_SQE_GETSOCKOPT:
        rc = translate_sockopt(record, sqe);
        break;
    case VSR_IO_SQE_TIMEOUT:
    case VSR_IO_SQE_TIMEOUT_UPDATE:
        rc = translate_timeout(kit, record, sqe);
        break;
    case VSR_IO_SQE_CANCEL:
        rc = translate_cancel(record, sqe);
        break;
    case VSR_IO_SQE_FILES_UPDATE:
        /* The kernel refuses a fixed file and reads the descriptors when
         * it runs the record; the table's size is checked here, so a slot
         * beyond it is -EINVAL whatever the kernel would answer, except
         * when offset + length wraps (open/uring-files-update-offset-wrap). */
        if ((flags & VSR_IO_SQE_FIXED_FILE) != 0) {
            rc = -EINVAL;
        } else if (record->addr == NULL) {
            rc = -EFAULT;
        } else if (record->length == 0 ||
                   record->offset + (uint64_t)record->length >
                       kit->files_registered) {
            rc = -EINVAL;
        } else {
            fill(sqe, IORING_OP_FILES_UPDATE, -1, record->addr, record->length,
                 record->offset);
        }
        break;
    case VSR_IO_SQE_PROVIDE: /* Handled synchronously by prep. */
    case VSR_IO_SQE_GETDENTS:
    default:
        rc = -EINVAL;
        break;
    }
    if (rc != 0) {
        return rc;
    }
    if (remember) {
        rc = remember_direct(kit, record->user_data, (int32_t)slot);
        if (rc != 0) {
            return rc;
        }
    }
    sqe->flags = (uint8_t)(sqe->flags | sqe_flags);
    sqe->user_data = record->user_data;
    return 0;
}

/* A NOP completing with `result` in the record's place: a record the
 * translation rejected, which fails its chain, or one the executor ran
 * itself. */
void vsr_io_ring_inject_result(struct io_uring_sqe *sqe,
                               const struct vsr_io_sqe *record, int result,
                               bool link)
{
    memset(sqe, 0, sizeof(*sqe));
    fill(sqe, IORING_OP_NOP, -1, NULL, (uint32_t)result, 0);
    sqe->nop_flags = IORING_NOP_INJECT_RESULT;
    sqe->user_data = record->user_data;
    if (link) {
        sqe->flags = IOSQE_IO_LINK;
    }
}

static int list_directory(const struct vsr_io_sqe *record);

void vsr_io_ring_prep(struct vsr_io_ring *kit, const struct vsr_io_sqe *record,
                      struct io_uring_sqe *sqe)
{
    int rc;

    switch (record->opcode) {
    case VSR_IO_SQE_PROVIDE:
        rc = record->flags == 0
                 ? vsr_io_ring_provide(kit, record->buffer_group, record->addr,
                                       record->length)
                 : -EINVAL;
        break;
    case VSR_IO_SQE_GETDENTS:
        rc = record->flags == 0 ? list_directory(record) : -EINVAL;
        break;
    default:
        rc = translate(kit, record, sqe);
        if (rc == 0) {
            return;
        }
        break;
    }
    vsr_io_ring_inject_result(sqe, record, rc,
                              (record->flags & VSR_IO_SQE_LINK) != 0);
    if (rc == 0 && record->opcode == VSR_IO_SQE_PROVIDE) {
        sqe->flags = IOSQE_CQE_SKIP_SUCCESS;
    }
}

/* ------------------------------------------------------------------------
 * CQE -> record
 * --------------------------------------------------------------------- */

static void resolve_direct(struct vsr_io_ring *kit, struct vsr_io_cqe *record)
{
    for (uint32_t i = 0; i < kit->directs_capacity; ++i) {
        struct vsr_io_ring_direct *direct = &kit->directs[i];

        if (direct->slot >= 0 && direct->user_data == record->user_data) {
            if (record->result == 0) {
                record->result = direct->slot;
            }
            direct->slot = -1;
            kit->directs_count--;
            return;
        }
    }
}

void vsr_io_ring_cqe(struct vsr_io_ring *kit, const struct io_uring_cqe *cqe,
                     struct vsr_io_cqe *record)
{
    uint16_t flags = 0;

    record->user_data = cqe->user_data;
    record->result = cqe->res;
    record->buffer_id = 0;
    if (cqe->flags & IORING_CQE_F_MORE) {
        flags |= VSR_IO_CQE_MORE;
    }
    if (cqe->flags & IORING_CQE_F_BUFFER) {
        flags |= VSR_IO_CQE_BUFFER;
        record->buffer_id = (uint16_t)(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
    }
    if (cqe->flags & IORING_CQE_F_BUF_MORE) {
        flags |= VSR_IO_CQE_BUFFER_MORE;
    }
    if (cqe->flags & IORING_CQE_F_NOTIF) {
        flags |= VSR_IO_CQE_NOTIF;
    }
    record->flags = flags;
    if (kit->directs_count > 0) {
        resolve_direct(kit, record);
    }
}

/* GETDENTS: opens the directory, reads entries from the position and closes
 * it again. Returns their bytes, 0 at the end, or a negative errno. */
static int list_directory(const struct vsr_io_sqe *record)
{
    /* The result is an int, and so is the kernel's own count of the room. */
    unsigned length = record->length < INT_MAX ? record->length : INT_MAX;
    long result;
    int fd;

    if (record->addr == NULL || record->addr2 == NULL) {
        return -EFAULT;
    }
    fd = openat(record->fd, record->addr, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    result = lseek(fd, (off_t)record->offset, SEEK_SET);
    if (result >= 0) {
        result = syscall(SYS_getdents64, fd, record->addr2, length);
    }
    if (result < 0) {
        result = -errno;
    }
    (void)close(fd);
    return (int)result;
}

static int kit_update_buffer(void *ctx, uint32_t index,
                             const struct vsr_io_region *region)
{
    struct vsr_io_ring *kit = ctx;
    struct io_uring_rsrc_update2 up;
    struct iovec iov = {0};
    uint64_t tag = 0;
    int rc;

    if (index >= kit->buffers_registered) {
        return -EINVAL;
    }
    if (region != NULL) {
        iov.iov_base = region->base;
        iov.iov_len = region->size;
    }
    /* An empty iovec clears the entry; the tag stays 0 (no notification
     * when the kernel drops its reference). */
    memset(&up, 0, sizeof(up));
    up.offset = index;
    up.data = as_u64(&iov);
    up.tags = as_u64(&tag);
    up.nr = 1;
    rc = kit_register(kit, IORING_REGISTER_BUFFERS_UPDATE, &up,
                      REGISTER_SIZED(up));
    if (rc < 0) {
        return rc;
    }
    kit->buffers[index].base = iov.iov_base;
    kit->buffers[index].size = iov.iov_len;
    return 0;
}

static struct vsr_io_ring_group *find_group(struct vsr_io_ring *kit,
                                            uint16_t group)
{
    for (uint32_t i = 0; i < VSR_IO_RING_GROUPS; ++i) {
        if (kit->groups[i].registered && kit->groups[i].group == group) {
            return &kit->groups[i];
        }
    }
    return NULL;
}

static int kit_buffer_ring(void *ctx, uint16_t group, uint32_t entries,
                           uint32_t flags, const struct vsr_io_region *memory)
{
    struct vsr_io_ring *kit = ctx;
    struct vsr_io_ring_group *entry = find_group(kit, group);
    struct io_uring_buf_reg reg;
    size_t page = page_size();
    int rc;

    memset(&reg, 0, sizeof(reg));
    reg.bgid = group;
    if (entries == 0) {
        if (entry == NULL) {
            return -ENOENT;
        }
        rc = kit_register(kit, IORING_UNREGISTER_PBUF_RING, &reg, 1);
        if (rc < 0) {
            return rc;
        }
        memset(entry, 0, sizeof(*entry));
        return 0;
    }
    if ((flags & ~(uint32_t)VSR_IO_BUFFER_RING_INCREMENTAL) != 0 ||
        !is_pow2(entries) || entries > MAX_RING_ENTRIES || memory == NULL ||
        memory->base == NULL || ((uintptr_t)memory->base & (page - 1)) != 0 ||
        memory->size < (size_t)entries * sizeof(struct io_uring_buf)) {
        return -EINVAL;
    }
    if (entry != NULL) {
        return -EEXIST;
    }
    for (uint32_t i = 0; i < VSR_IO_RING_GROUPS && entry == NULL; ++i) {
        if (!kit->groups[i].registered) {
            entry = &kit->groups[i];
        }
    }
    if (entry == NULL) {
        return -ENOSPC;
    }
    /* Zeroing the ring clears its tail, the kernel's starting point. */
    memset(memory->base, 0, (size_t)entries * sizeof(struct io_uring_buf));
    reg.ring_addr = as_u64(memory->base);
    reg.ring_entries = entries;
    if (flags & VSR_IO_BUFFER_RING_INCREMENTAL) {
        reg.flags = IOU_PBUF_RING_INC;
    }
    rc = kit_register(kit, IORING_REGISTER_PBUF_RING, &reg, 1);
    if (rc < 0) {
        return rc;
    }
    entry->ring_memory = memory->base;
    entry->entries = entries;
    entry->flags = flags;
    entry->tail = 0;
    entry->head = 0;
    entry->group = group;
    entry->registered = 1;
    return 0;
}

/* The kernel's head of a buffer ring: how far it has consumed. */
static int buffer_ring_head(struct vsr_io_ring *kit, uint16_t group,
                            uint32_t *head)
{
    struct io_uring_buf_status status;
    int rc;

    memset(&status, 0, sizeof(status));
    status.buf_group = group;
    rc = kit_register(kit, IORING_REGISTER_PBUF_STATUS, &status, 1);
    if (rc < 0) {
        return rc;
    }
    *head = status.head;
    return 0;
}

int vsr_io_ring_provide(struct vsr_io_ring *kit, uint16_t group,
                        const struct vsr_io_buffer *buffers, uint32_t count)
{
    struct vsr_io_ring_group *entry = find_group(kit, group);
    struct buf_ring_header *header;
    struct io_uring_buf *slots;
    uint32_t mask;
    uint32_t held;

    if (entry == NULL) {
        return -ENOENT;
    }
    if (count == 0) {
        return 0;
    }
    if (buffers == NULL) {
        return -EINVAL;
    }
    held = (uint16_t)(entry->tail - entry->head);
    if ((uint64_t)held + count > entry->entries) {
        /* Ask the kernel how far it has consumed before refusing. */
        uint32_t head;
        int rc = buffer_ring_head(kit, group, &head);

        if (rc < 0) {
            return rc;
        }
        entry->head = (uint16_t)head;
        held = (uint16_t)(entry->tail - entry->head);
        if ((uint64_t)held + count > entry->entries) {
            return -ENOSPC;
        }
    }
    /* Entries are written through a pointer to the entry array rather
     * than the kernel's bufs[0] member, which the bounds sanitizer (with
     * -fstrict-flex-arrays=3) rejects; entry 0's resv field is the ring
     * tail and stays untouched until the release store below. */
    header = entry->ring_memory;
    slots = entry->ring_memory;
    mask = entry->entries - 1;
    for (uint32_t i = 0; i < count; ++i) {
        struct io_uring_buf *slot = slots + ((entry->tail + i) & mask);

        slot->addr = as_u64(buffers[i].base);
        slot->len = buffers[i].length;
        slot->bid = buffers[i].id;
    }
    entry->tail = (uint16_t)(entry->tail + count);
    atomic_store_explicit(&header->tail, (uint16_t)entry->tail,
                          memory_order_release);
    return 0;
}

static void kit_random(void *ctx, void *bytes, size_t size)
{
    unsigned char *at = bytes;

    (void)ctx;
    while (size > 0) {
        ssize_t n = getrandom(at, size, 0);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            abort(); /* No entropy source: nothing sound to return. */
        }
        at += n;
        size -= (size_t)n;
    }
}

static const struct vsr_io_executor_ops registrar_ops = {
    .random = kit_random,
    .update_buffer = kit_update_buffer,
    .buffer_ring = kit_buffer_ring,
};

struct vsr_io_executor vsr_io_ring_registrar(struct vsr_io_ring *kit)
{
    return (struct vsr_io_executor){.ops = &registrar_ops, .ctx = kit};
}
