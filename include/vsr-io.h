#ifndef VSR_IO_H
#define VSR_IO_H

#include "vsr.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

/*
 * VSR-IO: Linux io_uring host for the VSR core.
 *
 * vsr.h separates a deterministic core from its environment. This header
 * applies the same split one level down. Every subsystem here (wire codec,
 * link handshake, log store, timers, bulk streams) is a deterministic planner
 * that emits work records and consumes completion records. The only thing that
 * touches the kernel is an EXECUTOR: an interface shaped like io_uring with two
 * implementations, a real ring (vsr_io_uring_*) and a deterministic simulation
 * (vsr-sim.h). Library code is byte-identical over both.
 *
 * The library is loop-less and has no callbacks. The caller owns one loop per
 * thread, shares its executor with the library, and exchanges ops and events
 * with it using the core's own vocabulary: an ENGINE (struct vsr_io) hosts one
 * or more REPLICAS (struct vsr_io_replica), each binding one core instance to
 * one store. Ops the engine can execute itself (SEND, LOAD, STORE, SYNC,
 * RECLAIM, RELEASE of the engine's own leases) never reach the caller; ops
 * that belong to the application (APPLY, READ_READY, SNAPSHOT_INSTALL,
 * REPLY, RELEASE of application leases) are forwarded verbatim and
 * completed through events, but for the first INSTALL of a recovery, which
 * the engine issues itself; the other snapshot ops are joint work of the
 * engine and the application (see "Application boundary").
 *
 * Ownership rules of vsr.h apply unchanged: leases pin input graphs, ops pin
 * output graphs, and every op except RELEASE and the informational kinds
 * listed below receives exactly one completion. No thread other than the owner
 * touches an engine, except through vsr_io_wake. There is no malloc on any
 * path: memory regions come from the caller, sized by the layout functions,
 * and are registered with the executor where the kernel benefits.
 *
 * Platform: Linux >= 6.18, driven through the io_uring syscalls directly
 * (no liburing; the library depends on libc alone). Required features are
 * used without fallbacks. vsr_io_uring_init probes the kernel once and fails
 * with -ENOSYS on a kernel without io_uring or lacking a feature its checks
 * cover. Those checks stop at Linux 6.15: a kernel between that and the
 * baseline passes init, then fails the records that need a feature it lacks
 * (docs/design/open/uring-baseline-unchecked-features.md). See
 * docs/design/io/overview.md for the design and docs/design/decisions/ for
 * the rationale behind it.
 */

#define VSR_IO_API_VERSION 1u  /* Source API of this header. */
#define VSR_IO_WIRE_VERSION 2u /* Frame and handshake format between nodes. */
#define VSR_IO_STORE_FORMAT 2u /* On-disk log format. */
#define VSR_IO_NO_NODE UINT64_C(0)
/* "VSRIO" little-endian: the first eight bytes a dialing engine sends on
 * every peer or stream connection, so a caller-owned listener can tell peers
 * from its own clients (see vsr_io_adopt). */
#define VSR_IO_WIRE_MAGIC UINT64_C(0x0000004F49525356)
/* "VSRLIB" little-endian: the first eight bytes of a bulk stream request
 * the engine makes for itself (the clients half of a snapshot fetch);
 * caller requests must not begin with it. */
#define VSR_IO_LIBRARY_MAGIC UINT64_C(0x000042494C525356)

/* -------------------------------------------------------------------------
 * Executor: a virtual io_uring
 *
 * A submission record (SQE) describes one kernel operation; a completion
 * record (CQE) reports its result. Records are plain C11 structs so that a
 * simulation can implement the same semantics without kernel headers. The
 * operation set is the subset the library needs; semantics follow io_uring
 * exactly where a flag is named after an io_uring flag, and the "Executor
 * contract" section of docs/design/io/uring.md states them once for both
 * implementations; tests/integration/executor_conformance checks them.
 * user_data is opaque to the executor and is returned unchanged in the
 * completion.
 *
 * Ownership of user_data: the top byte is the OWNER tag. The engine uses the
 * tag in vsr_io_options.owner (0 is a tag like any other); the caller uses
 * any other tag for its own records and dispatches completions by tag, so
 * one executor serves the library and the application in the same loop.
 * ---------------------------------------------------------------------- */

#define VSR_IO_OWNER_SHIFT 56
#define VSR_IO_OWNER(user_data) ((uint8_t)((user_data) >> VSR_IO_OWNER_SHIFT))
#define VSR_IO_USER_DATA(owner, value)                                         \
    (((uint64_t)(uint8_t)(owner) << VSR_IO_OWNER_SHIFT) |                      \
     ((value) & ((UINT64_C(1) << VSR_IO_OWNER_SHIFT) - 1)))

#define VSR_IO_SLOT_ALLOC (-1) /* DIRECT: let the executor pick a free slot. */

enum vsr_io_sqe_opcode {
    VSR_IO_SQE_NOP,
    VSR_IO_SQE_READ,  /* addr/length at offset; FIXED_BUFFER: buffer_index */
    VSR_IO_SQE_WRITE, /* same fields as READ */
    VSR_IO_SQE_READV, /* addr: vsr_io_vec[length]; FIXED_BUFFER: all in index */
    VSR_IO_SQE_WRITEV,    /* same fields as READV */
    VSR_IO_SQE_FSYNC,     /* op_flags: VSR_IO_FSYNC_DATASYNC */
    VSR_IO_SQE_FALLOCATE, /* offset/length; op_flags: Linux fallocate mode */
    VSR_IO_SQE_OPENAT,    /* fd: dir; addr: path; op_flags: O_* flags; length:
                            mode; DIRECT: fd2 = slot or SLOT_ALLOC */
    VSR_IO_SQE_CLOSE,     /* fd, or slot with FIXED_FILE */
    VSR_IO_SQE_RENAMEAT,  /* fd: dir; addr: old path; addr2: new path */
    VSR_IO_SQE_UNLINKAT,  /* fd: dir; addr: path */
    VSR_IO_SQE_MKDIRAT,   /* fd: dir; addr: path; length: mode */
    VSR_IO_SQE_STATX,     /* fd: dir; addr: path; addr2: struct statx; op_flags:
                            AT_* flags; length: STATX_* mask */
    VSR_IO_SQE_SOCKET,    /* length: domain; op_flags: type; offset: protocol;
                            DIRECT: fd2 slot */
    VSR_IO_SQE_CONNECT,   /* addr: struct sockaddr; length: its size */
    VSR_IO_SQE_BIND,      /* addr: struct sockaddr; length: its size */
    VSR_IO_SQE_LISTEN,    /* length: backlog */
    VSR_IO_SQE_ACCEPT,    /* op_flags: MULTISHOT; DIRECT allocates slots; result
                            is the descriptor or slot */
    VSR_IO_SQE_RECV,      /* op_flags: MULTISHOT, PEEK; BUFFER_SELECT from
                            buffer_group, else addr/length */
    VSR_IO_SQE_SEND,      /* op_flags: ZERO_COPY, VECTORED (addr: vecs,
                            length: count); FIXED_BUFFER: buffer_index */
    VSR_IO_SQE_SHUTDOWN,  /* length: SHUT_* how */
    VSR_IO_SQE_SETSOCKOPT, /* op_flags: level << 16 | name; addr/length: value */
    VSR_IO_SQE_GETSOCKOPT,     /* same fields; result is the value's length */
    VSR_IO_SQE_TIMEOUT,        /* offset: ns, ABSOLUTE in the executor clock or
                           relative; completes with -ETIME when it fires;
                           for callers: the engine arms none for itself */
    VSR_IO_SQE_TIMEOUT_UPDATE, /* addr2: target user_data as uint64; offset */
    VSR_IO_SQE_CANCEL,         /* offset: target user_data; op_flags: BY_FD (all
                            operations on fd), ALL (every match) */
    VSR_IO_SQE_FILES_UPDATE,   /* offset: first registered slot; addr:
                                  int32_t descriptors[length], -1 clears a
                                  slot; each slot takes its own reference
                                  and the descriptors stay open; result:
                                  the count updated */
    VSR_IO_SQE_PROVIDE,        /* buffer_group; addr: vsr_io_buffer[length]:
                                  provided by the executor itself before the
                                  batch's other records; no completion on
                                  success */
    VSR_IO_SQE_GETDENTS        /* fd: dir; addr: path; addr2: buffer, aligned
                                  to 8; length: its bytes; offset: 0, or the
                                  last entry's position; result: bytes of
                                  vsr_io_dirent entries, 0 at the end */
};

enum vsr_io_sqe_flags {
    VSR_IO_SQE_LINK = 1u << 0,          /* Next record runs after this one
                                           succeeds; failure fails the chain. */
    VSR_IO_SQE_FIXED_FILE = 1u << 1,    /* fd is a registered slot. */
    VSR_IO_SQE_FIXED_BUFFER = 1u << 2,  /* Memory lies in registered region
                                           buffer_index. */
    VSR_IO_SQE_BUFFER_SELECT = 1u << 3, /* RECV takes a provided buffer. */
    VSR_IO_SQE_SKIP_SUCCESS = 1u << 4,  /* No completion unless it fails. */
    VSR_IO_SQE_DIRECT = 1u << 5         /* Result descriptor goes to a slot. */
};

enum vsr_io_sqe_op_flags {
    VSR_IO_FSYNC_DATASYNC = 1u << 0,
    VSR_IO_ACCEPT_MULTISHOT = 1u << 0,
    VSR_IO_RECV_MULTISHOT = 1u << 0,
    VSR_IO_RECV_PEEK = 1u << 1,      /* Return bytes without consuming them. */
    VSR_IO_SEND_ZERO_COPY = 1u << 0, /* Two completions: result, then NOTIF. */
    VSR_IO_SEND_VECTORED = 1u << 1,
    VSR_IO_TIMEOUT_ABSOLUTE = 1u << 0,
    VSR_IO_CANCEL_BY_FD = 1u << 0,
    VSR_IO_CANCEL_ALL = 1u << 1
};

struct vsr_io_vec {
    void *base;
    size_t length;
};

/* 64 bytes on common 64-bit ABIs. Unused fields are zero. */
struct vsr_io_sqe {
    uint8_t opcode; /* enum vsr_io_sqe_opcode */
    uint8_t flags;  /* enum vsr_io_sqe_flags */
    uint16_t buffer_group;
    int32_t fd;
    uint64_t user_data;
    uint64_t offset;
    const void *addr;
    const void *addr2;
    uint32_t length;
    uint32_t op_flags; /* enum vsr_io_sqe_op_flags or Linux flags per opcode */
    uint16_t buffer_index;
    uint16_t reserved16;
    int32_t fd2;
    uint64_t reserved;
};

/* One entry of a GETDENTS buffer, laid out as getdents64(2) writes it. The
 * next one starts `length` bytes after it. */
struct vsr_io_dirent {
    uint64_t inode;
    int64_t position; /* Where the entry after this one is read from. */
    uint16_t length;
    uint8_t type; /* DT_*, DT_UNKNOWN when the filesystem doesn't say. */
    char name[];  /* NUL-terminated. */
};

enum vsr_io_cqe_flags {
    VSR_IO_CQE_MORE = 1u << 0,        /* Multishot: more completions follow;
                                         also on the first of the two
                                         completions of a zero-copy send. */
    VSR_IO_CQE_BUFFER = 1u << 1,      /* buffer_id names the provided buffer. */
    VSR_IO_CQE_BUFFER_MORE = 1u << 2, /* Incremental consumption: the kernel
                                         keeps the rest of that buffer. */
    VSR_IO_CQE_NOTIF = 1u << 3        /* Zero-copy send: buffers released. */
};

/* 16 bytes. result is the operation result or a negative errno. */
struct vsr_io_cqe {
    uint64_t user_data;
    int32_t result;
    uint16_t flags; /* enum vsr_io_cqe_flags */
    uint16_t buffer_id;
};

struct vsr_io_region {
    void *base;
    size_t size;
};

struct vsr_io_buffer {
    void *base;
    uint32_t length;
    uint16_t id;
    uint16_t reserved;
};

enum vsr_io_buffer_ring_flags {
    VSR_IO_BUFFER_RING_INCREMENTAL = 1u << 0 /* Partial consumption allowed. */
};

/*
 * Two record kinds are registration work rather than kernel operations, so
 * that a planner emits it as data like any other record
 * (decisions/pure-engine-primitives: the engine's primitives never call the
 * executor). FILES_UPDATE installs descriptors into registered slots from
 * `offset` (io_uring's FILES_UPDATE): each slot takes its own reference, the
 * descriptors stay open and the caller's, -1 empties a slot; the result is
 * the number of slots updated before the first failure, or -EBADF for a
 * bad first descriptor, -EINVAL for slots beyond the table (or before
 * registration), -EFAULT for a NULL addr; FIXED_FILE, FIXED_BUFFER,
 * BUFFER_SELECT and DIRECT are -EINVAL. PROVIDE appends the `length`
 * buffers at addr to ring `buffer_group` as provide() does, before any
 * other record of the same submit_and_wait batch reaches the kernel, so a
 * receive armed in the batch sees them; it produces no completion when it
 * succeeds and one with provide()'s errno when it fails; it takes no flags
 * and never follows a LINK record (-EINVAL). The buffers array is read
 * during the call.
 *
 * GETDENTS is a third kind that io_uring has no operation for: the ring
 * lists the directory itself, so submit_and_wait blocks while it is read. It
 * completes once, takes no flags and never follows a LINK record (-EINVAL).
 *
 * All functions except wake are called only by the owner thread. Errors are
 * negative errno values. Registered files, buffer regions, and buffer rings
 * are executor-wide resources shared by every user of the executor; the
 * engine allocates its slots, region indexes, and groups from the ranges the
 * options below reserve for it, and never touches others.
 *
 * submit_and_wait submits every record (the executor handles a full submission
 * queue internally), then waits until `want` completions are available or
 * `deadline_ns` (executor clock; VSR_NO_DEADLINE never) passes. A positive
 * min_wait_ns batches: once at least one completion exists, waiting continues
 * only until min_wait_ns has elapsed since the call. want=0 with deadline_ns
 * <= now never blocks. *taken (taken may be NULL) is the records taken,
 * counted from the batch's start: count when it returns 0. A negative errno
 * comes with the prefix taken: those records complete as above, the others
 * produce no completion and had no effect, and the call does not wait. A
 * chain is taken whole or not at all. PROVIDE records run first wherever
 * they sit: when *taken > 0 every one of the batch has run, when it is 0
 * none has. An
 * executor's own failure that it keeps, returning it from every later
 * call, is a programming error (decisions/errno-classes: EINVAL, EBADF,
 * EFAULT...); a shortage or environment errno is returned once, and the
 * next call tries again. reap moves up to capacity completions to the caller.
 * now is the monotonic clock in nanoseconds, always below VSR_NO_DEADLINE.
 * random fills bytes from the executor's entropy source: getrandom in
 * production, the seeded generator in simulation.
 * wake makes a blocked or future submit_and_wait return promptly; it is the
 * only thread-safe entry point.
 */
struct vsr_io_executor_ops {
    uint64_t (*now)(void *ctx);
    void (*random)(void *ctx, void *bytes, size_t size);
    int (*submit_and_wait)(void *ctx, const struct vsr_io_sqe *sqes,
                           uint32_t count, uint32_t *taken, uint32_t want,
                           uint64_t min_wait_ns, uint64_t deadline_ns);
    uint32_t (*reap)(void *ctx, struct vsr_io_cqe *cqes, uint32_t capacity);
    int (*register_files)(void *ctx, uint32_t slots);
    int (*update_file)(void *ctx, uint32_t slot, int fd); /* fd < 0 clears */
    int (*register_buffers)(void *ctx, uint32_t regions); /* sparse table */
    int (*update_buffer)(void *ctx, uint32_t index,
                         const struct vsr_io_region *region); /* NULL clears */
    int (*buffer_ring)(void *ctx, uint16_t group, uint32_t entries,
                       uint32_t flags, const struct vsr_io_region *memory);
    int (*provide)(void *ctx, uint16_t group,
                   const struct vsr_io_buffer *buffers, uint32_t count);
    void (*wake)(void *ctx);
};

struct vsr_io_executor {
    const struct vsr_io_executor_ops *ops;
    void *ctx;
};

/*
 * Production executor over one io_uring instance. The ring is created with
 * SINGLE_ISSUER, a registered ring descriptor, and the CQ size below; its
 * rings are the kernel's pages, mapped by init and unmapped by deinit. wake
 * uses an eventfd polled by the ring. sqpoll_idle_ms > 0 selects SQPOLL
 * (pinned to sqpoll_cpu unless UINT32_MAX); without it the ring runs
 * DEFER_TASKRUN, which SQPOLL excludes. napi_busy_poll_us > 0 registers
 * NAPI busy polling. IOPOLL rings cannot serve sockets and are not created
 * here. file_slots and buffer_regions size the sparse registered tables;
 * the memory of a provided-buffer ring is the caller's, handed to
 * buffer_ring (the engine keeps it in its metadata region).
 */
struct vsr_io_uring_options {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t file_slots;
    uint32_t buffer_regions;
    uint32_t sqpoll_idle_ms;
    uint32_t sqpoll_cpu; /* UINT32_MAX: unpinned */
    uint32_t napi_busy_poll_us;
    uint32_t reserved;
};

struct vsr_io_need {
    size_t size;
    size_t alignment;
};

/* Executor state, one page-aligned region. Returns OK/EINVAL/ELIMIT. */
int vsr_io_uring_layout(const struct vsr_io_uring_options *options,
                        struct vsr_io_need *need);
/* memory must satisfy the layout; returns OK or a negative errno: -ENOSYS
 * for a kernel without io_uring or lacking a feature init's checks cover,
 * -EPERM when io_uring is disabled for the caller, -EINVAL for options the
 * kernel refuses. The baseline is Linux >= 6.18, but the checks stop at
 * Linux 6.15: a kernel between that and the baseline passes init, then fails
 * the records that need a feature it lacks
 * (docs/design/open/uring-baseline-unchecked-features.md). */
int vsr_io_uring_init(void *memory, size_t size,
                      const struct vsr_io_uring_options *options,
                      struct vsr_io_executor *out);
/* Cancels every record still in flight and discards its completion, then
 * closes the ring: every registered resource is released and the memory
 * is the caller's. A record the kernel cannot cancel (a zero-copy send
 * awaiting its NOTIF, an operation in progress in a kernel worker) still
 * completes during the kernel's asynchronous teardown, into the record's
 * buffers: see such records complete before calling this. */
void vsr_io_uring_deinit(struct vsr_io_executor *executor);
/* The ring descriptor, readable when completions are pending, for callers
 * that embed the loop in epoll or another ring's EPOLL_WAIT. */
int vsr_io_uring_fd(const struct vsr_io_executor *executor);

/*
 * Translation kit for an application-owned ring. The caller owns the ring,
 * drives its queues, and handles wakeups (e.g. with an eventfd read on the
 * ring). These requirements are not checked:
 *
 * - Use Linux >= 6.18 with SUBMIT_ALL and ordinary 64-byte SQEs and 16-byte
 *   CQEs (no SQE128, CQE32 or mixed entries), without IOPOLL. Unsupported
 *   operations fail when used, not at kit initialization. One thread
 *   prepares, submits, reaps and registers; SINGLE_ISSUER is allowed.
 * - Register sparse file and buffer tables before vsr_io_init. The options
 *   give the actual SQ and CQ counts and the registered table sizes (zero
 *   for an unused table). The tables must cover the engine's reserved ranges;
 *   install or clear any fixed buffers used by kit records via its registrar
 *   so it knows their bounds. Do not separately modify the engine's slots,
 *   regions or buffer groups.
 * - Have SQ room for a whole batch (at least limits.batch) before calling
 *   vsr_io_prepare. Fill and publish its entries together, in record order
 *   without interleaving other entries in the batch; linked chains depend on
 *   this, including when SQPOLL consumes entries as soon as the tail moves.
 *   End each chain within the batch (no LINK on its last record). Submit
 *   every prepared entry; do not drop any. Keep the engine's user_data
 *   owner tag reserved for its records and dispatch its completions to it.
 *
 * NO_SQARRAY, a registered ring descriptor for the caller's enters, and
 * DEFER_TASKRUN | COOP_TASKRUN are recommended, not required. A
 * DEFER_TASKRUN ring does not reliably wake epoll or another ring polling it;
 * omit DEFER_TASKRUN if waiting elsewhere. The kit always registers through
 * the ordinary, unregistered fd value supplied in ring_fd.
 *
 * There is no kit deinit. The kit borrows the fd, mapped SQE array and sparse
 * tables; keep them live until the engine and kit are done with them. Finish
 * engine teardown and complete or cancel and reap outstanding kit work before
 * reusing its storage. Closing a ring is asynchronous; close alone does not
 * make memory the kernel can still write safe to reuse.
 */
struct vsr_io_ring;
struct io_uring_sqe;
struct io_uring_cqe;

struct vsr_io_ring_options {
    int ring_fd; /* Ordinary ring descriptor, not a registered index. */
    struct io_uring_sqe *sqes;
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t file_slots;
    uint32_t buffer_regions;
};

/* Caller storage only. Both return VSR_OK, VSR_EINVAL or VSR_ELIMIT.
 * Layout does not inspect ring_fd or sqes. Init checks the storage and its
 * arguments but neither inspects nor interacts with the ring. */
int vsr_io_ring_layout(const struct vsr_io_ring_options *options,
                       struct vsr_io_need *need);
int vsr_io_ring_init(void *memory, size_t size,
                     const struct vsr_io_ring_options *options,
                     struct vsr_io_ring **out);
/* Fill one free final slot in the mapped SQE array, not a temporary to
 * copy: auxiliaries belong to that slot. Prep neither advances the SQ nor
 * submits. A rejected record becomes a NOP carrying its negative errno,
 * user_data and LINK so it fails its chain.
 *
 * PROVIDE and GETDENTS must have no flags and must not follow a LINK record
 * in the same submission. Prep runs them before SQ publication. PROVIDE
 * appends to the buffer ring and leaves a skip-success NOP on success, or
 * a NOP carrying the negative errno on failure. If cached room is short,
 * prep refreshes the head with IORING_REGISTER_PBUF_STATUS on ring_fd; a
 * failed query supplies its errno and insufficient room gives -ENOSPC. This
 * call waits for neither disk nor network and runs on the one thread that
 * prepares, submits and registers. Only a query advances the cached head,
 * so expect one about once per ring's worth of buffers provided.
 *
 * GETDENTS blocks for a directory read and leaves a NOP with its result.
 * Stores issue it only while opening. Prep makes no other system calls. */
void vsr_io_ring_prep(struct vsr_io_ring *kit, const struct vsr_io_sqe *record,
                      struct io_uring_sqe *sqe);
/* Translate each CQE from a kit record only once, without advancing the CQ.
 * A named DIRECT record without SKIP_SUCCESS must have user_data distinct
 * from all other outstanding kit records until its CQE is translated. */
void vsr_io_ring_cqe(struct vsr_io_ring *kit, const struct io_uring_cqe *cqe,
                     struct vsr_io_cqe *record);
/* Only random, update_buffer and buffer_ring are available. */
struct vsr_io_executor vsr_io_ring_registrar(struct vsr_io_ring *kit);

/* -------------------------------------------------------------------------
 * Addresses and nodes
 *
 * A NODE is a transport identity: one process that may host replicas of
 * several groups. Replica IDs are per cluster (vsr_member.id); the caller
 * tells the engine which node may act as which replica of which cluster.
 * That table is used both to dial peers and to authorize inbound envelopes,
 * so it is also the administrative authorization list the core contract
 * requires for members, learners, and discovery peers.
 * ---------------------------------------------------------------------- */

/* A socket address as the kernel takes it: AF_INET, AF_INET6, or AF_UNIX,
 * pathname or abstract. length is the number of bytes of sockaddr in use. */
struct vsr_io_address {
    uint32_t length;
    uint32_t reserved;
    struct sockaddr_storage sockaddr;
};

/*
 * Link authentication. The handshake is a sans-IO state machine per link.
 * TRUSTED: peers assert their node ID; integrity by CRC32C only. For private
 *   fabrics or an authenticating underlay such as WireGuard or IPsec.
 * EXTERNAL: after TCP setup the engine emits a HANDSHAKE op with the raw
 *   descriptor; the caller runs any protocol it likes (TLS with kTLS, for
 *   example) without blocking the loop and completes with the node identity.
 * KEYED: reserved for a built-in challenge-response over a keyed hash; not
 *   implemented, EINVAL.
 * The mode is a cluster-wide policy; a peer proposing another is refused.
 */
enum vsr_io_handshake_mode {
    VSR_IO_HANDSHAKE_TRUSTED,
    VSR_IO_HANDSHAKE_EXTERNAL,
    VSR_IO_HANDSHAKE_KEYED
};

/* -------------------------------------------------------------------------
 * Engine
 * ---------------------------------------------------------------------- */

struct vsr_io;
struct vsr_io_replica;
struct vsr_io_op;
struct vsr_io_event;

/* Fixed capacities, positive except caller_slabs. Memory is sized from them,
 * never grown. */
struct vsr_io_limits {
    uint32_t replicas;       /* Groups attachable to this engine. */
    uint32_t nodes;          /* Node table entries. */
    uint32_t authorizations; /* (cluster, replica) -> node entries. */
    uint32_t links;          /* Connections of every kind, both directions. */
    uint32_t link_queue;     /* Pending SEND ops per node before RETRY. */
    uint32_t streams;        /* Concurrent bulk streams, both roles. */
    uint32_t stream_window;  /* Outstanding DATA or WRITE per stream. */
    uint32_t events;         /* Queued caller events per replica. */
    uint32_t ops;            /* Forwarded ops queued for vsr_io_poll. */
    uint32_t batch;          /* Records per vsr_io_prepare, at least 5. */
    uint32_t slabs;          /* Payload pool: slab count... */
    uint32_t slab_bytes;     /* ...and size, a multiple of the page size. */
    uint32_t caller_slabs;   /* Slabs kept for vsr_io_slab_acquire; 0: none. */
    uint32_t file_slots; /* Registered file slots reserved for the engine. */
    uint32_t buffer_regions; /* Registered regions reserved for the engine. */
};

/*
 * Sizing rules, checked by vsr_io_layout and vsr_io_attach (ELIMIT):
 * slab_bytes must hold the largest frame of every attached replica (its
 * message_bytes plus every header the frame carries, computed from the
 * core limits), one stream chunk plus framing, and the largest store record
 * plus two blocks of alignment, so a frame fits one slab, a straddling
 * frame is copied into a fresh one, and a LOAD's records fit one slab (a
 * cold read brings them in, a hot LOAD is copied from the ring). slabs must be at least 2 * links + streams * (stream_window +
 * 1) + 4 * replicas + 5 + caller_slabs: vsr_io_layout and vsr_io_init
 * check that, with no replica attached. The pool has four shares: the
 * engine's reserve of links + streams * stream_window + 4 * replicas + 1
 * slabs (a send slab per link for its frame headers, the chunk reads of
 * every stream window, per replica a cold-load or recovery read slab and
 * three snapshot staging slabs, one reassembly slab), the caller's share,
 * the leases', and the ring's, at least links + streams + 4 slabs (one per
 * link receiving). Each attach adds its replica's share to the leases': a
 * slab for each of its input_leases + events lease regions. A MESSAGE lease
 * keeps its whole receive slab however small the message, and the core
 * releases the leases of the log entries it caches only when a later entry
 * overwrites them, so with fewer slabs than leases the cache could hold
 * every slab, receives would end with no buffer, and nothing could arrive
 * to overwrite an entry. The attach is ELIMIT unless slabs - reserve -
 * caller_slabs - (links + streams + 4) covers the lease regions of every
 * replica not yet detached, the new one included (a STOPPED replica counts
 * until it is detached). While an entry of limits.replicas is free, the
 * leases' share is all of that room, for a replica attached later to find
 * its slabs; once every entry is attached, the surplus goes to the ring.
 * Whatever part of the reserve, the caller's share and the leases' share is
 * not held stays out of the ring, since the kernel returns a provided slab
 * only once it has filled it. More slabs than that buy receive throughput.
 * file_slots covers the listeners, every link, one per stream (the file a
 * served stream reads), and per replica the log, the directory, the kept
 * clients files (base, latest capture, pending base) and the transient
 * clients files (a capture being written, a fetch or base load, a file
 * opened for its SYNC). The check requires only two per replica beyond the
 * first three terms: those 2 * replicas are the stores' own, for each
 * replica's directory and log, and nothing else takes them. Everything else
 * shares the rest, file_slots - 2 * replicas: a snapshot step that finds
 * none free retries later, a link's takeover closes and redials, a served
 * stream is refused with RETRY. A store waits (ENFILE in its status) for a
 * slot of its own only while a detached replica's are still being
 * emptied.
 * buffer_regions covers one region for the payload pool plus one per
 * attached replica for its tail buffers.
 */

struct vsr_io_options {
    struct vsr_io_executor executor;
    uint64_t node;                       /* Own node identity, nonzero. */
    const struct vsr_io_address *listen; /* Accept peers and streams here;
                                             copied by vsr_io_init; set up
                                             through the executor on the first
                                             prepare. A failed setup or accept
                                             is made again after the backoff
                                             (an environment errno, such as
                                             EADDRINUSE, shows in
                                             vsr_io_stats.waiting meanwhile);
                                             only a programming errno, such as
                                             EINVAL, is fatal:
                                             vsr_io_stats.failure. */
    uint32_t listen_count;               /* Zero: dial only; at most 8. */
    uint32_t handshake;                  /* enum vsr_io_handshake_mode */
    struct vsr_io_limits limits;
    uint32_t file_slot_base;     /* First executor slot/region/group index */
    uint32_t buffer_region_base; /* the engine may use; the caller keeps */
    uint16_t buffer_group;       /* the rest for itself. */
    uint8_t owner;               /* user_data owner tag of the engine. */
    uint8_t nodelay;             /* Nonzero: TCP_NODELAY on every link, its
                                    result ignored (none on a dialed AF_UNIX
                                    link); 0: none. No default. */
    uint64_t connect_backoff_ns; /* Initial redial delay; doubles to 16x. */
    uint64_t handshake_timeout_ns;
    uint64_t dial_timeout_ns;     /* Close a dialed link still pending this
                                     long after its dial, -ETIMEDOUT; 0:
                                     handshake_timeout_ns. */
    uint64_t idle_timeout_ns;     /* Close a link idle this long; 0 never. */
    uint64_t wait_min_ns;         /* vsr_io_run: completion batching. */
    uint32_t wait_min_complete;   /* vsr_io_run: completions to batch for. */
    uint32_t send_coalesce_bytes; /* Gather up to this many bytes per send. */
    uint32_t zero_copy_bytes;     /* Sends at or above use SEND_ZERO_COPY. */
    uint32_t stream_chunk_bytes;  /* Bulk stream frame payload. */
    uint32_t cache_line_bytes;    /* Power of two or 0, else EINVAL; the
                                     engine's layout does not use it
                                     (open/engine-cache-line-unused). */
    uint32_t reserved;
};

/* Regions the caller supplies: metadata (engine arena) and the payload pool,
 * which is page-aligned and registered with the executor. */
struct vsr_io_layout {
    struct vsr_io_need metadata;
    struct vsr_io_need payload;
};

int vsr_io_layout(const struct vsr_io_options *options,
                  struct vsr_io_layout *layout);
/*
 * Copies options; registers the payload pool region at buffer_region_base
 * and the provided-buffer ring at buffer_group with the executor (the file
 * and buffer tables themselves are executor-wide and registered by whoever
 * created the executor); seeds the engine's generator once from the
 * executor's random; queues the listener setup for the first prepare.
 * The executor must supply random, update_buffer and buffer_ring. No other
 * executor callbacks are required to drive the engine with the primitives.
 * Regions must satisfy the layout and stay fixed until deinit. Returns OK,
 * EINVAL, ELIMIT, or a negative errno from the executor's calls.
 */
int vsr_io_init(const struct vsr_io_options *options,
                const struct vsr_io_region *metadata,
                const struct vsr_io_region *payload, struct vsr_io **out);
/* Stops accepting and closes every link and stream after their pins end.
 * EBUSY while a replica is attached, else OK (also when called again).
 * Asynchronous: keep driving the loop until vsr_io_stats.closed, then
 * deinit, which releases the executor registrations. */
int vsr_io_close(struct vsr_io *io);
int vsr_io_deinit(struct vsr_io *io); /* EBUSY until closed. */
/* Thread-safe. Wakes the owner's loop; the next poll sees nothing new.
 * Does nothing if the executor does not supply wake. */
void vsr_io_wake(struct vsr_io *io);

/*
 * Node table and authorization. A node must be set before it is authorized
 * (EINVAL otherwise); clearing it removes its authorizations. Changing a
 * node's address closes its links, and revoking an authorization closes
 * the node's links once no (cluster, replica) names it any more; a SEND
 * queued on them completes with RETRY. authorize with node = VSR_IO_NO_NODE
 * revokes. A NULL address records a CALLER-DIALED node: the engine never
 * connects to it and instead emits a LINK_WANTED op, on its redial backoff
 * schedule, whenever it needs a link and has none; the caller connects
 * however it likes and adopts the socket. node_set is ELIMIT when the node
 * table (limits.nodes) is full and EINVAL for VSR_IO_NO_NODE or a
 * malformed address; authorize is ELIMIT when the authorization table is
 * full and EINVAL for a zero cluster; node_clear is EINVAL for an unknown
 * node.
 */
int vsr_io_node_set(struct vsr_io *io, uint64_t node,
                    const struct vsr_io_address *address);
int vsr_io_node_clear(struct vsr_io *io, uint64_t node);
int vsr_io_authorize(struct vsr_io *io, struct vsr_id cluster, uint64_t replica,
                     uint64_t node);

/*
 * Adopt a connected socket as a link; the engine owns the descriptor from
 * now on. With flags zero the caller has already run the cluster's handshake
 * or its own authentication, and node is the authenticated peer. HANDSHAKE
 * instead runs the configured handshake mode on the socket, as an inbound
 * link (node = VSR_IO_NO_NODE, identity from the handshake) or, with
 * OUTBOUND, as a dialed link to the expected node: this is how a
 * caller-owned listener hands over the peer connections it demultiplexes
 * and how a caller-dialed node gets its link. Every peer or stream
 * connection starts with VSR_IO_WIRE_MAGIC, so a caller-owned listener can
 * tell a peer from one of its own clients with a PEEK receive and adopt the
 * socket with its stream untouched. Returns OK, ELIMIT when no link slot is
 * free, or EINVAL.
 */
enum vsr_io_adopt_flags {
    VSR_IO_ADOPT_HANDSHAKE = 1u << 0,
    VSR_IO_ADOPT_OUTBOUND = 1u << 1 /* Only with HANDSHAKE. */
};

int vsr_io_adopt(struct vsr_io *io, int fd, uint64_t node, uint32_t flags);

/* Link state toward one node, for role and health decisions. Several
 * established links to one node are legal (both ends dialed at once): the
 * link dialed by the lower node identity, oldest first, carries the sends,
 * so both ends agree and the others go idle and are closed by the idle
 * timeout. With idle_timeout_ns 0 they never close, so limits.links must
 * count two per peer node plus one per stream, or a checkpoint FETCH can
 * find no free link and retry for good. */
enum vsr_io_node_state {
    VSR_IO_NODE_UNLINKED, /* No link and none in progress. */
    VSR_IO_NODE_PENDING,  /* Dialing, waiting for the caller, or handshaking. */
    VSR_IO_NODE_LINKED    /* At least one established link. */
};

struct vsr_io_node_status {
    uint32_t state;            /* enum vsr_io_node_state */
    uint32_t links;            /* Established links of every kind. */
    uint64_t linked_since_ns;  /* Executor clock; 0 while unlinked. */
    uint64_t last_received_ns; /* Last frame accepted from the node; 0 never.
                                  A MESSAGE body the replica rejects and a
                                  stream frame the stream module refuses
                                  move it too
                                  (open/link-rejected-message-received-time). */
    uint64_t next_dial_ns;     /* Backoff deadline while UNLINKED, else
                                  VSR_NO_DEADLINE. */
    int32_t last_error;        /* Negative errno of the last failure, or 0. */
    uint32_t reserved;
};

/* EINVAL for an unknown node. */
int vsr_io_node_status(const struct vsr_io *io, uint64_t node,
                       struct vsr_io_node_status *status);

/* -------------------------------------------------------------------------
 * Loop entry points
 *
 * One iteration, in this order (see docs/design/io/overview.md, "A loop-less
 * library", for the diagram):
 *   1. reap:     ex->reap(); for each cqe: owner tag == engine ?
 *                vsr_io_complete() : the caller's own handling
 *   2. run:      do { vsr_io_poll(); caller steps; vsr_io_submit(); }
 *                while (ops returned or events submitted)
 *   3. prepare:  vsr_io_prepare() into the batch; caller appends its own
 *                records; deadline = min(engine, caller)
 *   4. block:    ex->submit_and_wait(batch, want, min_wait, deadline)
 * When submit_and_wait returns an errno (decisions/errno-classes):
 *   - a programming one (EINVAL, EBADF, EFAULT...) stops the loop: the
 *     engine cannot know what became of its records;
 *   - any other refused the records from *taken on. Keep them, in order,
 *     less the PROVIDE records when *taken > 0 (those ran). Then make one
 *     call with no records, want 1 and the deadline now + the backoff:
 *     connect_backoff_ns << min(n - 1, 4) after the n-th refusal in a row.
 *     The iterations after it reap and run as usual but skip step 3, the
 *     caller's records included: each offers the kept records first and
 *     alone, until a call takes them all. A PROVIDE record points at
 *     buffers that the next vsr_io_prepare rewrites.
 * vsr_io_complete only translates and queues. vsr_io_poll steps every core
 * with its queued events plus one TIME(now) event, coalescing through
 * vsr_step_many, executes what the engine owns into internal link and store
 * queues, and returns the forwarded ops. vsr_io_prepare flushes those queues
 * into records: sends coalesced per link, STOREs packed into one write and,
 * if a SYNC is pending, one flush; receives and accepts re-armed; recycled
 * slabs provided. The engine arms no timer of its own: every engine
 * deadline (core deadlines, dial backoff, handshake and idle timeouts,
 * flush interval, sync delay, stream inactivity, clients-file retries,
 * completions it holds back) is reported as the *deadline_ns of
 * vsr_io_prepare, which the loop passes to submit_and_wait.
 * The iteration is therefore the batching boundary, and wait_min_ns/want
 * in step 4 trade latency for batching.
 * now_ns is read once per iteration from the executor and shared by caller
 * and engine so simulation time reaches the core through the same path.
 * ---------------------------------------------------------------------- */

enum vsr_io_poll_flags {
    VSR_IO_POLL_MORE = 1u << 0, /* Runnable work remains; poll again before
                                   prepare, with or without new events. */
    VSR_IO_POLL_OUTPUT_FULL = 1u << 1 /* ops array filled; implies MORE. */
};

int vsr_io_complete(struct vsr_io *io, const struct vsr_io_cqe *cqes,
                    uint32_t count);
int vsr_io_poll(struct vsr_io *io, uint64_t now_ns, struct vsr_io_op *ops,
                uint32_t capacity, uint32_t *count, uint32_t *flags);
/* Accepts a prefix of events in order; unconsumed events are resubmitted
 * after the next poll. Reasons for stopping mirror vsr_step_many. A full queue
 * is AGAIN. EINVAL: TIME, MESSAGE, ROOM and CLIENT_ROOM events (the engine
 * gives its cores those itself), a replica not attached or STOPPED, a lease
 * with VSR_IO_LEASE_ENGINE set, data without a lease or a lease without data,
 * and after a STOP every REQUEST, CLIENT_QUERY, READ and CHECKPOINT for that
 * replica. A REQUEST of one client too many is taken like any other: the
 * primary's core answers it with a REPLY of VSR_REPLY_LIMIT (max_clients). */
int vsr_io_submit(struct vsr_io *io, const struct vsr_io_event *events,
                  uint32_t count, uint32_t *consumed);
/* Fills at most capacity records (at least 5: EINVAL below); *deadline_ns
 * is the earliest engine deadline or VSR_NO_DEADLINE, or the engine's
 * current time when the records filled capacity or a stream waits for
 * nothing but the next poll, and must reach submit_and_wait. Records left
 * over stay queued. The four calls above never call the executor:
 * registration work goes out as FILES_UPDATE and PROVIDE records
 * (decisions/pure-engine-primitives). */
int vsr_io_prepare(struct vsr_io *io, uint64_t now_ns, struct vsr_io_sqe *sqes,
                   uint32_t capacity, uint32_t *count, uint64_t *deadline_ns);

/*
 * Ready-made loop for callers without one. It is the iteration above, with
 * its rule for a refused submission, and four optional application hooks.
 * complete receives the caller's completions; step receives forwarded ops
 * and returns events to submit; prepare appends the caller's records and
 * returns its deadline; refused receives each event the engine refuses
 * with EINVAL or ELIMIT (a STREAM_OPEN without a free stream or link) and
 * that status, before the event is dropped. AGAIN keeps events for the next
 * round. vsr_io_stats.waiting shows the errno of a refused submission while
 * it is neither a shortage nor a programming error, until a call takes
 * every record. vsr_io_run returns OK when every replica is detached and
 * the engine is closed, or vsr_io_stats.failure once set: a programming
 * errno from submit_and_wait sets it. If the executor does not supply now,
 * reap or submit_and_wait, vsr_io_run returns VSR_EINVAL before entering the
 * loop or calling any hook.
 */
struct vsr_io_hooks {
    void *ctx;
    void (*complete)(void *ctx, const struct vsr_io_cqe *cqe);
    uint32_t (*step)(void *ctx, const struct vsr_io_op *ops, uint32_t count,
                     struct vsr_io_event *events, uint32_t capacity);
    uint64_t (*prepare)(void *ctx, struct vsr_io_sqe *sqes, uint32_t capacity,
                        uint32_t *count);
    void (*refused)(void *ctx, const struct vsr_io_event *event, int status);
};

int vsr_io_run(struct vsr_io *io, const struct vsr_io_hooks *hooks);

/* -------------------------------------------------------------------------
 * Application boundary: forwarded ops and caller events
 *
 * Every op is a struct vsr_op inside a wrapper naming its replica and kind.
 * Kind CORE carries a core op verbatim, with the same pin and completion
 * rules as vsr.h: complete it with a CORE event of type VSR_EVENT_COMPLETE
 * and the same id. Forwarded core ops are APPLY, READ_READY, all SNAPSHOT_*
 * ops, REPLY (arg is the caller's route, opaque to the engine), and RELEASE
 * of caller leases. The other kinds are engine-level rails; their op.data
 * points at the kind's descriptor, op.id is nonzero when a completion is
 * required and zero for informational kinds, and op.arg is per kind.
 * A rail descriptor lives in the engine's op ring: op.data is valid until
 * the caller's next call into the engine other than the status accessors
 * (vsr_io_get_stats, vsr_io_node_status, vsr_io_replica_status).
 *
 * Leases: caller lease IDs must have VSR_IO_LEASE_ENGINE clear; the engine's
 * own leases have it set and never reach the caller. Reply routes and read
 * cookies are the caller's; the engine passes them through unchanged.
 *
 * Snapshot ops are joint (docs/design/io/snapshot.md). The
 * engine generates the snapshot id: the SNAPSHOT_CAPTURE it forwards
 * carries a task whose checkpoint template already has the id, and the
 * caller returns that id with its manifest; the engine writes the
 * checkpoint's client table to clients-<id> meanwhile and completes to
 * the core only when both halves are done. If the engine's half of a
 * SNAPSHOT_CAPTURE fails, the caller isn't told, whatever its own half came to,
 * and no later op names the id. So when a SNAPSHOT_CAPTURE comes, the caller
 * deletes any image of an earlier one that no SNAPSHOT_SYNC asked for.
 * SNAPSHOT_FETCH is forwarded only after the engine pulled its clients file from the peer over its
 * own stream (if that fails, the core op completes without involving the
 * caller: RETRY for a lost stream, FAILED for a local file error or bytes
 * that fail verification, else the source's END status, CORRUPT reading as
 * FAILED); SNAPSHOT_SYNC and SNAPSHOT_DROP are forwarded and completed to
 * the core when the file is durable, or unlinked, and the caller completed.
 * Each half of a SNAPSHOT_SYNC may be RETRY, when its files aren't on media
 * for a reason that can pass, such as a full disk: the core then drops the
 * snapshot, never syncs it again and takes another. The engine's half is
 * RETRY for the errnos that a running store waits out ("Replicas and the
 * store"). The caller must not sync again after an fsync that failed and
 * answer OK, since that proves nothing. Any other non-OK status of either
 * half fences the replica, and wins over a RETRY of the other.
 * A DROP is forwarded only once the store revision its task names is on
 * media, since a crash before that can bring back a log that still needs
 * the snapshot: in VSR_REPLICATED mode, up to a flush interval later, or as
 * long as the disk fails. If the store stops writing first, it completes
 * without the caller, and both halves' files stay. The DROP of a snapshot
 * that this run captured, or transferred by a FETCH, and whose SNAPSHOT_SYNC
 * completed RETRY waits for nothing, since no log names it. A DROP whose file
 * a served stream still reads completes at the caller's completion, and the
 * file is unlinked after the stream ends.
 *
 * SNAPSHOT_INSTALL is forwarded verbatim, with one exception. When a start
 * under RECOVER finds a log that names a checkpoint, for a FULL member that
 * isn't RETIRED, the engine itself forwards the INSTALL of that checkpoint
 * before the core hears of the log, and answers the core's own INSTALL of
 * it without the caller. The caller executes and completes it as any other;
 * its status, which can carry no data, decides about the log:
 *
 * - OK: the start goes on.
 * - NOT_FOUND or CORRUPT: the image is missing or damaged. The log is set
 *   aside as a damaged one (VSR_IO_STORE_DAMAGED_IMAGE) and the replica
 *   recovers from its peers.
 * - Any other status fences the replica with VSR_FAILURE_APPLICATION, and
 *   the log stays in place.
 *
 * An application that answered NOT_FOUND or CORRUPT must no longer count
 * that image as one it holds. An INSTALL comes before the next APPLY, of no
 * checkpoint or of one fetched from a peer, which may have the same id: a
 * later FETCH of that id has to bring the image whole. No DROP comes for the
 * images of a log set aside.
 * ---------------------------------------------------------------------- */

#define VSR_IO_LEASE_ENGINE (UINT64_C(1) << 63)

enum vsr_io_op_kind {
    VSR_IO_OP_CORE,         /* op: vsr_op verbatim; replica set. */
    VSR_IO_OP_HANDSHAKE,    /* data: vsr_io_handshake; completion required. */
    VSR_IO_OP_STREAM_SERVE, /* data: vsr_io_stream_serve; completion needed. */
    VSR_IO_OP_STREAM_DATA,  /* data: vsr_io_stream_data; completion releases
                               the slab bytes. */
    VSR_IO_OP_STREAM_END,   /* data: vsr_io_stream_end; informational, on
                               both sides of a stream. */
    VSR_IO_OP_STREAM_WRITTEN, /* data: vsr_io_stream_written; informational:
                                 that write's buffers or file range are no
                                 longer read. */
    VSR_IO_OP_STATUS,         /* data: vsr_status of replica, a copy per op;
                               informational. Emitted when STATE_CHANGED or
                               when `refused`, `damaged`, `waiting` or the
                               files set aside of the store's status
                               change, and once at STOPPED, the last. */
    VSR_IO_OP_LINK_WANTED     /* data: vsr_io_link_wanted; informational: a
                               caller-dialed node needs a link. */
};

/* 48 bytes on common 64-bit ABIs. */
struct vsr_io_op {
    struct vsr_io_replica *replica; /* NULL for engine-level kinds. */
    uint32_t kind;                  /* enum vsr_io_op_kind */
    uint32_t reserved;
    struct vsr_op op;
};

enum vsr_io_direction { VSR_IO_INBOUND, VSR_IO_OUTBOUND };

/*
 * EXTERNAL handshake. The descriptor is connected, the VSR_IO_WIRE_MAGIC
 * preamble has been sent (OUTBOUND) or consumed (INBOUND), and the
 * descriptor is owned by the caller until completion. Complete with status
 * OK and data = vsr_io_handshake_done to install the link, or any other
 * status to close it. The engine does not read or write the socket
 * meanwhile. OUTBOUND names the expected node; an INBOUND identity must be
 * a node in the table.
 */
struct vsr_io_handshake {
    int32_t fd;
    uint32_t direction; /* enum vsr_io_direction */
    uint64_t node;      /* OUTBOUND: expected; INBOUND: VSR_IO_NO_NODE. */
    struct vsr_io_address peer;
};

struct vsr_io_handshake_done {
    uint64_t node; /* Authenticated identity; must match for OUTBOUND. */
};

/*
 * A caller-dialed node (vsr_io_node_set with a NULL address) has no link.
 * Connect and vsr_io_adopt with HANDSHAKE | OUTBOUND; the op repeats on the
 * redial backoff schedule until a link exists.
 */
struct vsr_io_link_wanted {
    uint64_t node;
    uint32_t attempt; /* Consecutive emissions without a link, from 1. */
    uint32_t reserved;
};

/*
 * Bulk streams: a byte flow from a source node to a requester over its own
 * connection, so a large transfer never delays protocol messages. Request
 * bytes are the caller's, which is where differential transfer lives. Every
 * chunk is CRC32C-checked by the engine. Flow control is credit: at most
 * stream_window DATA ops outstanding at the requester and WRITE events
 * outstanding at the source; receiving pauses when the caller is behind.
 *
 * Requester: submit STREAM_OPEN {id = own cookie, node, request bytes under
 * a caller lease}; receive STREAM_DATA ops in order and complete each after
 * consuming or copying its bytes; receive STREAM_END exactly once with the
 * status and total bytes, after which the cookie may be reused. A caller
 * fulfilling SNAPSHOT_FETCH completes the core op only after STREAM_END.
 *
 * Source: receive STREAM_SERVE {stream, node, request bytes}; complete it
 * with OK to accept or any other status to refuse; then submit STREAM_WRITE
 * events, each either caller buffers under a lease or a file range on a
 * registered slot, in order (vsr_io_submit refuses one with AGAIN while
 * stream_window writes are queued: resubmit after a STREAM_WRITTEN);
 * STREAM_WRITTEN reports when a write's bytes are no longer read, for every
 * queued write in order, also when the stream ends early; submit
 * STREAM_CLOSE {stream, status} last, status an enum vsr_io_status up to
 * VSR_IO_CANCELLED (else EINVAL). CLOSE is taken once, also after the stream
 * ended under the caller (connection loss, a read failure, the engine closing)
 * until its STREAM_END is emitted, while WRITE is EINVAL once the stream ended;
 * a CLOSE or WRITE racing a STREAM_END not yet polled may be EINVAL. A file
 * range is on a slot the caller owns: one of the engine's file_slots is
 * EINVAL. The engine sends caller buffers in place, with no copy of its own,
 * and zero-copy only by the send flag rule below: pool memory, or a send of
 * at least zero_copy_bytes, on a link that has not refused zero-copy. A file
 * range is read into pool slabs, stream_chunk_bytes at a time with fixed-buffer
 * reads, and sent chunk by chunk exactly like buffers, so no pipe or splice
 * is involved; a read error, or a file ending inside the range, ends the
 * stream with FAILED.
 * Connection loss ends the stream on both sides with VSR_IO_RETRY, as does
 * no progress for handshake_timeout_ns. Request bytes beginning with
 * VSR_IO_LIBRARY_MAGIC are the engine's own and are never offered to the
 * caller as STREAM_SERVE, nor accepted from a caller's STREAM_OPEN.
 *
 * Leases: the engine emits no RELEASE op for the lease of a STREAM_OPEN or
 * a STREAM_WRITE. The request bytes are no longer read once the stream's
 * STREAM_END arrived; a write's buffers once its STREAM_WRITTEN did.
 */
struct vsr_io_stream_serve {
    uint64_t stream;
    uint64_t node;
    struct vsr_span request;
};

struct vsr_io_stream_data {
    uint64_t stream;       /* The requester's cookie. */
    uint64_t offset;       /* Byte position of this chunk in the stream. */
    struct vsr_span bytes; /* Pool slab bytes; pinned until completion. */
};

struct vsr_io_stream_end {
    uint64_t stream; /* Requester: its cookie; source: the served handle. */
    uint64_t bytes;  /* Bytes delivered or sent before the end. */
    int32_t status;  /* enum vsr_io_status, at most VSR_IO_CANCELLED */
    uint32_t reserved;
};

struct vsr_io_stream_written {
    uint64_t stream;
    uint64_t write; /* The caller's write id from vsr_io_stream_write. */
};

enum vsr_io_event_kind {
    VSR_IO_EVENT_CORE,         /* event: vsr_event verbatim; replica set.
                                  Accepted types: REQUEST, CLIENT_QUERY, READ,
                                  CHECKPOINT, COMPLETE, STOP. The other types
                                  are the engine's and return EINVAL. */
    VSR_IO_EVENT_COMPLETE,     /* Completion of a HANDSHAKE, STREAM_SERVE or
                                  STREAM_DATA op: event.id = op id and
                                  event.status; data is a vsr_io_handshake_done
                                  for a successful HANDSHAKE, copied during the
                                  call, else NULL; lease is zero. */
    VSR_IO_EVENT_STREAM_OPEN,  /* event.id: cookie; data: vsr_io_stream_open;
                                  lease covers the request bytes. */
    VSR_IO_EVENT_STREAM_WRITE, /* data: vsr_io_stream_write; lease covers
                                  caller buffers, zero for a file range. */
    VSR_IO_EVENT_STREAM_CLOSE  /* event.id: stream; event.status. */
};

/* 48 bytes on common 64-bit ABIs. */
struct vsr_io_event {
    struct vsr_io_replica *replica; /* NULL for engine-level kinds. */
    uint32_t kind;                  /* enum vsr_io_event_kind */
    uint32_t reserved;
    struct vsr_event event;
};

struct vsr_io_stream_open {
    uint64_t node;
    struct vsr_span request; /* At most VSR_IO_STREAM_REQUEST_BYTES. */
};

enum vsr_io_write_kind { VSR_IO_WRITE_BUFFERS, VSR_IO_WRITE_FILE };

struct vsr_io_stream_write {
    uint64_t stream;
    uint64_t write;  /* Caller's write id, reported by STREAM_WRITTEN. */
    uint32_t kind;   /* enum vsr_io_write_kind */
    uint32_t slot;   /* FILE: registered file slot owned by the caller. */
    uint64_t offset; /* FILE: byte offset. */
    uint64_t length; /* FILE: byte count. */
    struct vsr_blob buffers; /* BUFFERS: gathered in order. */
};

#define VSR_IO_STREAM_REQUEST_BYTES 4096u

/* Engine-level completions and STREAM_END use enum vsr_io_status of vsr.h
 * with the same meanings: OK, RETRY for a lost connection or refused
 * stream, FAILED for a permanent error, CANCELLED when the engine closes. None
 * is VSR_IO_REFUSED. */

/* -------------------------------------------------------------------------
 * Payload pool for the caller
 *
 * The caller may take slabs of the registered payload pool for its own
 * bytes: request bodies it will submit, file I/O it issues itself. A taken
 * slab is the caller's until released, and the engine does not provide it
 * to the kernel meanwhile. The send rule is exact: a coalesced vectored
 * send whose vectors all lie inside the payload pool (frame headers always
 * do; bodies do when they are received bytes or caller bytes in taken
 * slabs) goes SEND_ZERO_COPY | VECTORED with FIXED_BUFFER on the pool's
 * single registered region; a send with any vector outside the pool (tail
 * buffers, the core arena, caller memory) goes SEND_ZERO_COPY | VECTORED
 * without FIXED_BUFFER, which pins the pages per send, when its bytes reach
 * zero_copy_bytes, and plain VECTORED SEND (kernel copy) below. A link
 * whose socket refuses a zero-copy send (-EOPNOTSUPP: Linux has none on
 * AF_UNIX) sends those bytes again, and everything after, as plain
 * VECTORED SENDs. Release a slab only when no lease, op, or record of the
 * caller still covers it.
 * The caller holds at most limits.caller_slabs slabs at once, and the
 * engine never hands the part of that share the caller does not hold to
 * the kernel, which returns a provided slab only once it has filled it.
 * acquire returns OK, ELIMIT once the caller holds caller_slabs slabs (or,
 * transiently, while the engine's own users hold more than its reserve and
 * use the untaken share), or EINVAL (a closing engine included).
 * ---------------------------------------------------------------------- */

struct vsr_io_slab {
    void *base;
    uint32_t length; /* slab_bytes */
    uint16_t id;     /* Provided-buffer id, for release. */
    uint16_t region; /* Registered region index, for FIXED_BUFFER records. */
};

int vsr_io_slab_acquire(struct vsr_io *io, struct vsr_io_slab *slab);
int vsr_io_slab_release(struct vsr_io *io, uint16_t id);

/* -------------------------------------------------------------------------
 * Replicas and the store
 *
 * A replica binds one core instance to one directory holding its store: the
 * file `log`, a device-style preallocated file of superblocks and segment
 * slots, and one `clients-<snapshot id>` file per retained checkpoint holding
 * that checkpoint's completed-client table. The engine executes LOAD, STORE,
 * SYNC and RECLAIM against it. Its contract is the storage section of
 * docs/vsr-api.md; what follows are the physical policies.
 *
 * The directory must exist, and its own name is the caller's to make
 * durable: the engine fsyncs the directory, so that the files in it keep
 * their names after a crash, but never its parent. A missing log is created
 * as `log.tmp`, replacing one that an earlier crash left, then flushed and
 * renamed, so a crash leaves a whole `log` or none.
 *
 * STORE completes as soon as its record is packed into the tail buffers and
 * indexed: readable, not durable. Only SYNC waits for the write and a flush.
 * Records are packed by copy into the block-aligned registered tail ring,
 * which mirrors the file and is also the read cache; the file is opened
 * with O_DIRECT unless direct_io is zero. A written block never gets other
 * bytes: every write starts at a block boundary, pads its last block,
 * and the next write starts at the next boundary. Each vsr_io_prepare
 * issues at most one record write per replica, from where the last one
 * ended to the end of its extent (a contiguous run of the tail ring); a
 * segment header is a write of its own; up to inflight_writes are in
 * flight. A STORE completion is held only while its record would overwrite
 * ring bytes not yet on media (written, and flushed under
 * VSR_IO_SYNC_FDATASYNC), while unwritten bytes exceed
 * write_behind_bytes, while it needs a segment slot
 * that is not free yet, while its TRUNCATE removes more ops than the index
 * has room to keep for the revisions not yet reclaimed, while the log is
 * being created, and behind an earlier held STORE; on a FULL replica, a
 * RESTORE, or a PUBLISH of a snapshot that is neither the latest capture
 * nor the current base, also waits for its clients file to be read. Those
 * are the only times storage latency reaches the core. In replicated mode
 * the core never issues SYNC, so the log is write-behind: flushed every
 * flush_interval_ns, and its only role is recovery and catch-up. Recovery
 * scans live segments from the newer superblock. A record that is short,
 * fails its CRC, or breaks the sequence inside a block ends only that
 * block, and the chain of records resumes at the next block boundary; such
 * a verdict at a block boundary ends the walk of that segment, and the
 * chain goes on to its successor. A chain that ends below the durable
 * prefix is damage, in either durability mode, the prefix being the greatest
 * durable sequence any persisted record or superblock carries, so only the
 * transactions that the last flush before a crash covered, until a later
 * record or the idle superblock write (within flush_interval_ns, 100 ms when
 * zero) persists that sequence, can read as a torn tail instead.
 * Every start mode recovers an existing log and creates a missing one;
 * under RECOVER a missing log reports NOT_FOUND before it is created.
 * A damaged log, or one whose clients file is damaged or missing, is
 * CORRUPT under NEW and JOIN. Under RECOVER, where a damaged or missing
 * image of the application counts too ("Application boundary"), it is set
 * aside: `log` and every `clients-<id>` of the directory are renamed to
 * `<name>.<suffix>`, and the start goes on as without a log, so that the
 * replica recovers from its peers. A clients file left without a log is
 * set aside too. The library never touches a file set aside again: they
 * keep their size until the operator removes them (vsr_io_store_status).
 * RECOVER of a whole log unlinks every `clients-<id>` that its checkpoint
 * doesn't name and every `clients-<id>.tmp`. NEW and JOIN are REFUSED, with
 * nothing changed, over a log with a record, a `clients-<id>` or a file set
 * aside: a replica ran there.
 * A full log empties itself. The store tells the core how many entries it still
 * takes (vsr_io_store_status.room), for as many bytes as the log surely has and
 * for max_entries, and always keeps back what two checkpoints, a start and a
 * few view changes store. Without room for an entry, a replica takes a
 * checkpoint by itself, whatever checkpoint_interval is, and takes no entry
 * meanwhile: a primary's requests wait without a reply, then go on once slots
 * are free. While the log may have more slots, up to max_segments, the store
 * allocates the next one before it comes to that, and goes on without it when
 * the disk has no place for it. What an application stores between two
 * checkpoints should therefore fit the log; a smaller one costs a checkpoint
 * each time it is full, and the wait for it.
 *
 * The smallest log. vsr_io_replica_layout and vsr_io_attach return ELIMIT,
 * before anything in the directory is opened or changed, unless
 *
 *     (segments - 1) * usable >= reserve + entry
 *
 * so that a log whose checkpoint has freed all it can takes one more entry of
 * the largest size and the next checkpoint. Each entry pays for its own record,
 * for one that stores it again, and for its commitment and its result: a short
 * replica whose log holds only entries nobody commits stores them again at the
 * log's end, and the slots behind them free. The entries not yet applied are
 * at most ((slots - 1) * usable - reserve) / entry, for the slots the file has.
 * With the limits of the core options, result_bytes and manifest_bytes rounded
 * up to 8, and up(n) for n rounded up to block_bytes:
 *
 *     record  = up(2072)
 *     entry   = 2 * up(2400 + command_bytes) + record + up(2112 + result_bytes)
 *     reserve = 16 * record + 2 * up(manifest_bytes)
 *     largest = 2072 + message_bytes + 2 * manifest_bytes +
 *               batch_entries * (368 + result_bytes), rounded up to 8
 *     usable  = segment_bytes - up(1316 + manifest_bytes) - largest -
 *               block_bytes, or 0 if that is less
 *
 * With blocks of 4096 bytes, segments of 64 MiB, a message_bytes of 1 MiB, a
 * batch_entries of 64, commands and results of 64 KiB and a manifest of 4 KiB,
 * `usable` is 61819880 bytes, `reserve` 73728 and `entry` 212992: two segments
 * are enough, each surely takes 290 such entries, and two hold 289 not yet
 * applied. Only `segments` counts here, not what max_segments may add: the disk
 * may be full.
 *
 * A STORE waits for a slot while a growth, a RECLAIM or checkpoint on its way
 * to the media, a running CAPTURE or a queued LOAD can give it one. With none
 * of them, or with more than max_entries ops in the log or trimmed from it but
 * retained by unreclaimed revisions, it fails with FAILED, which fences the
 * replica. What is kept back prevents that, but for a replica whose hard state
 * changes again and again while it can neither take a checkpoint nor read the
 * entries it would store again.
 *
 * A disk that is full or fails for now makes a running replica wait, in both
 * durability modes; it never ends it. A write, a flush, a growth, a read of
 * the log, or a read of the clients file that a checkpoint needs, that fails
 * with ENOMEM, ENOBUFS, EAGAIN, EBUSY, EINTR, EMFILE, ENFILE, ENOSPC, EDQUOT,
 * EIO, ENODATA, EILSEQ, EBADMSG or EUCLEAN, or a write that comes back short, is made again after
 * 10 ms, then after twice as long each time, up to 1 s, without limit. After a
 * failed flush everything since the last good one is written again first. The
 * store keeps every byte that is not on media and drops nothing: meanwhile it
 * takes STOREs up to write_behind_bytes unwritten, then holds them, so that
 * the core takes no more writes, and it goes on by itself once the disk works.
 * While a read fails, the other loads that must read wait too, and what the
 * core needs them for; a load whose records are all still in memory, such as
 * the client's record a primary loads for a request, is answered meanwhile.
 * A snapshot whose clients file can't be written or synced is taken again
 * ("Application boundary"). vsr_io_store_status.waiting says what it waits
 * for. Any other errno, such as EBADF or EROFS, fails the store, and with it
 * the replica: only a new start helps. Bytes read back that fail their
 * checksum fail the replica too.
 * ---------------------------------------------------------------------- */

enum vsr_io_sync_mode {
    VSR_IO_SYNC_DSYNC,    /* Write with O_DSYNC; no separate flush. */
    VSR_IO_SYNC_FDATASYNC /* Plain write, then fdatasync. */
};

struct vsr_io_store_options {
    uint32_t block_bytes;        /* Power of two >= 512; 4096 is
                                    recommended. */
    uint32_t segments;           /* Slots allocated at creation, at least 2;
                                    "The smallest log" says how many. */
    uint32_t max_segments;       /* Growth bound; equal to segments: fixed. */
    uint32_t max_entries;        /* Retained log entries the index can hold. */
    uint32_t max_clients;        /* Distinct client incarnations the group
                                    takes: a deployment-wide limit, identical
                                    on every replica, since the contract never
                                    forgets one. The primary's core answers
                                    VSR_REPLY_LIMIT to a new one past it; the
                                    others go on. */
    uint32_t inflight_writes;    /* Concurrent record writes, at least 1;
                                    2 is recommended. */
    uint64_t segment_bytes;      /* Nonzero multiple of block_bytes; 64 MiB
                                    is recommended. */
    uint64_t sync_delay_ns;      /* Hold a flush to batch SYNCs; 0 holds
                                    none. */
    uint64_t flush_interval_ns;  /* Replicated mode write-behind cadence and
                                    idle superblock delay; 0 means 100 ms. */
    uint64_t write_behind_bytes; /* Unwritten bytes before STORE waits. */
    uint64_t cache_bytes;        /* Tail ring, a multiple of block_bytes and at
                               least write_behind_bytes + twice the largest
                               record + twice the segment header +
                               block_bytes, so a held STORE always
                               proceeds once the disk works. Under
                               VSR_IO_SYNC_FDATASYNC it also keeps what is
                               written and not flushed: the store flushes by
                               itself once that is half of it. */
    uint8_t direct_io;           /* 1 opens the log with O_DIRECT, the
                                    recommended setting; 0 opens it
                                    buffered. */
    uint8_t sync_mode;           /* enum vsr_io_sync_mode */
    uint8_t reserved[6];
};

/* Why a start was refused (docs/design/io/store-open.md, "Refusals"). */
enum vsr_io_store_refusal {
    VSR_IO_STORE_NOT_REFUSED,
    VSR_IO_STORE_REFUSED_USED, /* NEW or JOIN over the files of a store. */
    VSR_IO_STORE_REFUSED_FORMAT,
    VSR_IO_STORE_REFUSED_CLUSTER,
    VSR_IO_STORE_REFUSED_REPLICA,
    VSR_IO_STORE_REFUSED_DURABILITY,
    VSR_IO_STORE_REFUSED_BLOCK_BYTES,
    VSR_IO_STORE_REFUSED_SEGMENT_BYTES,
    VSR_IO_STORE_REFUSED_HEADER_BLOCKS, /* The core limits it comes from. */
    VSR_IO_STORE_REFUSED_MAX_SEGMENTS,
    VSR_IO_STORE_REFUSED_MAX_ENTRIES,
    VSR_IO_STORE_REFUSED_MAX_CLIENTS,
    VSR_IO_STORE_REFUSED_LIMITS /* Another limit of the core options. */
};

/* What a start found damaged (docs/design/io/store-open.md, "Damage"). */
enum vsr_io_store_damage {
    VSR_IO_STORE_NOT_DAMAGED,
    VSR_IO_STORE_DAMAGED_LOG, /* Or missing, with clients files left. */
    VSR_IO_STORE_DAMAGED_CLIENTS,
    VSR_IO_STORE_DAMAGED_IMAGE /* As the application said. */
};

#define VSR_IO_STORE_ASIDE 8u

struct vsr_io_store_status {
    uint64_t readable; /* Last packed transaction. */
    uint64_t written;  /* Last transaction whose write completed. A failed
                          flush takes it back to the last flushed one, until
                          the rest is written again. */
    uint64_t durable;  /* Last transaction that a SYNC acknowledged or
                          recovery found; in replicated mode, the last one on
                          media. */
    uint64_t log_begin;
    uint64_t log_end;
    uint64_t unwritten_bytes;
    uint64_t used_bytes;
    uint64_t capacity_bytes;
    uint64_t room; /* The entries that the log still takes, as last reported to
                      the core. 0 while the store opens, and while the log
                      waits for a checkpoint to empty it, or, with `waiting`,
                      for the disk too. UINT64_MAX, no limit, once the store has
                      failed. */
    uint32_t live_segments;
    uint32_t entries;
    uint32_t clients;
    int32_t error;    /* The errno that failed the store, negative, or zero. One
                         that the store waits out isn't here. */
    uint32_t refused; /* enum vsr_io_store_refusal */
    uint32_t damaged; /* enum vsr_io_store_damage */
    int32_t waiting;  /* errno of the failure that the store waits out, in an
                         open or while it runs, positive, or zero. It stays
                         until what failed succeeds. Of several, a write's or
                         a flush's comes first, then a growth's, then a read's
                         of the log, then that of the library's file of a
                         snapshot, which the replica reads, writes or syncs. A
                         STATUS op reports each change. */
    uint32_t aside_files; /* Files set aside that the directory holds: those
                             named `log.<suffix>` and `clients-<id>.<suffix>`,
                             a suffix being 16 lowercase hexadecimal digits.
                             As of the open's last listing of the directory. */
    uint64_t aside[VSR_IO_STORE_ASIDE]; /* Their first distinct suffixes,
                                           then zeros. */
};

struct vsr_io_replica_options {
    struct vsr_options core; /* Borrowed during attach; copied. */
    struct vsr_io_store_options store;
    const char *path; /* Store directory; must exist, its own name made
                         durable by the caller (an fsync of its parent).
                         Copied by attach (1 to 4095 bytes). Opened
                         relative to AT_FDCWD; a simulation maps that to
                         the node's virtual root. */
    uint32_t reserved;
};

/* metadata: replica bookkeeping, the core arena and the store indexes.
 * tail: block-aligned store tail buffers, registered with the executor. */
struct vsr_io_replica_layout {
    struct vsr_io_need metadata;
    struct vsr_io_need tail;
};

int vsr_io_replica_layout(const struct vsr_io *io,
                          const struct vsr_io_replica_options *options,
                          struct vsr_io_replica_layout *layout);
/*
 * Initializes the core in the metadata region, opens or creates the store
 * according to core.start_mode, and starts driving the instance on the next
 * poll. Returns OK, EINVAL (also for a cluster another attached replica
 * runs, or a closing engine), ELIMIT (also when the pool does not hold a
 * slab for each lease region of this replica and of the attached ones: see
 * the sizing rules; nothing is registered then), EBUSY when limits.replicas
 * is reached (checked before the pool), or a negative errno from
 * registering the tail. The cluster's authorizations should be in
 * place first; peers that are not yet authorized are dialed once they are.
 * After a STOP event the replica refuses REQUEST, CLIENT_QUERY, READ and
 * CHECKPOINT with EINVAL and takes no more MESSAGEs or served files.
 */
int vsr_io_attach(struct vsr_io *io,
                  const struct vsr_io_replica_options *options,
                  const struct vsr_io_region *metadata,
                  const struct vsr_io_region *tail,
                  struct vsr_io_replica **out);
/* Only after the STATUS op reporting STOPPED, once the store's own
 * write-behind writes and flushes have completed and no op naming the
 * replica waits to be polled. A stopping replica doesn't sit out a disk that
 * fails: it tries each failed operation once more at once, and if that fails
 * too the store fails, which ends the wait with what is unwritten lost. An
 * operation that the kernel never completes holds the detach. The detach
 * closes the store (the next prepare empties the file slots of its directory,
 * log and clients files) and releases the tail registration. EBUSY otherwise;
 * keep driving the loop. The regions are the caller's again;
 * vsr_io_replica_core still returns the core, for vsr_deinit. */
int vsr_io_detach(struct vsr_io_replica *replica);
/* The core's status says what the replica waits for (its `waiting`, enum
 * vsr_waiting), the store's the errno it waits out (its `waiting`). */
void vsr_io_replica_status(const struct vsr_io_replica *replica,
                           struct vsr_status *core,
                           struct vsr_io_store_status *store);
struct vsr *vsr_io_replica_core(struct vsr_io_replica *replica);
struct vsr_io_replica *
vsr_io_replica_find(struct vsr_io *io, struct vsr_id cluster, uint64_t replica);

/* -------------------------------------------------------------------------
 * Engine statistics and health
 * ---------------------------------------------------------------------- */

struct vsr_io_stats {
    uint32_t replicas;
    uint32_t links;         /* Established, any kind. */
    uint32_t links_pending; /* Dialing or handshaking. */
    uint32_t streams;
    uint32_t slabs_free;
    uint32_t closed; /* 1 once vsr_io_close has finished. */
    int32_t failure; /* Negative errno of a fatal executor error. */
    /* Positive errno of an environment failure the engine waits out and
     * retries after its backoff (an errno that is neither a shortage nor a
     * programming error, such as EADDRINUSE), or 0: a listener's, lowest
     * index first, else a failed clear of an engine file slot, else
     * vsr_io_run's last refused submission. It stays until what failed
     * succeeds. A shortage (ENOMEM, ENOBUFS, EAGAIN, EBUSY, EINTR, EMFILE,
     * ENFILE) is retried too, and never shown. */
    int32_t waiting;
    uint64_t bytes_sent;
    uint64_t bytes_received;
    uint64_t sends; /* Kernel send operations issued. */
    uint64_t sends_zero_copy;
    uint64_t messages_sent;    /* Core SEND ops completed OK. */
    uint64_t messages_retried; /* Core SEND ops completed RETRY. */
    uint64_t frames_rejected;  /* Bad CRC, unauthorized, or malformed. */
    uint64_t writes;           /* Store record writes. */
    uint64_t flushes;
};

void vsr_io_get_stats(const struct vsr_io *io, struct vsr_io_stats *stats);

#endif /* VSR_IO_H */
