#ifndef VSR_SIM_H
#define VSR_SIM_H

#include "vsr-io.h"

#include <stddef.h>
#include <stdint.h>

/*
 * VSR-SIM: a deterministic simulated world for vsr-io executors.
 *
 * One world holds a virtual clock, a virtual network, one virtual disk per
 * node, a seeded generator, and a fault model. Every node obtains a
 * struct vsr_io_executor to drive the same records as on Linux: multishot accept and recv,
 * provided-buffer rings with incremental consumption, peek receives,
 * zero-copy sends with a second NOTIF completion, linked records,
 * cancellation, absolute and relative timeouts, registered files and buffer
 * regions, and wake. Engine and application code therefore run
 * byte-identical over the simulation and over io_uring; the only difference
 * is who advances time.
 *
 * Nothing here blocks. submit_and_wait records the node's want, min_wait_ns
 * and deadline_ns and returns; the harness runs each node's loop iteration
 * in turn whenever vsr_sim_ready says its wait is satisfied, and calls
 * vsr_sim_advance in between. The whole world is single-threaded. Given the
 * same seed, the same options, and the same sequence of harness calls, every
 * completion, delivery, fault, and clock value repeats exactly, so a failure
 * is replayable from the seed plus the harness's own action trace.
 *
 * This header is test infrastructure. Unlike the core and the engine, the
 * world allocates internally with malloc and may invoke a trace callback;
 * the application core and the engine under test still allocate nothing and
 * receive no application callbacks. The world composes no cluster: which nodes exist,
 * what runs on them, and which invariants hold are the harness's, because
 * the application core is application-specific.
 *
 * Errors: vsr_sim_ready and vsr_sim_alive return 0 or 1, and vsr_sim_advance
 * returns a count, 0 or -1 (see Scheduling). Every other int function returns
 * 0 on success or a negative errno: -EINVAL for a bad node index or argument,
 * -ENOENT for a missing path, -ENOTDIR and -EISDIR for a path of the wrong
 * kind, -ENAMETOOLONG for a path component over 255 bytes, -ENOMEM from
 * vsr_sim_create. The world never returns VSR_EINVAL (which is -EPERM as an
 * errno). Once created, the world treats memory exhaustion as fatal: it prints
 * a diagnostic and aborts, as a harness bug would.
 *
 * Ownership enforcement: the executor checksums the bytes a record reads
 * (WRITE, WRITEV, SEND sources) at submission and verifies them when the
 * record completes (at the NOTIF for a zero-copy send), and checksums a
 * provided buffer when it is provided and verifies it when it leaves the
 * ring, when the ring is unregistered, and when the node crashes; it also
 * refuses to provide a buffer that overlaps one the kernel still owns or
 * the source of a record in flight. A violation aborts the process with a
 * diagnostic naming the node and the record's user_data: it is a bug in
 * the code under test, never a scenario. Because vsr_sim_crash verifies
 * what the node's executor still references, the memory of a node's
 * in-flight records and provided buffers must be valid when the harness
 * crashes it; tear the engine down after the crash, as a process would.
 */

#define VSR_SIM_API_VERSION 1u
#define VSR_SIM_NO_NODE UINT32_MAX
/* Directory descriptor meaning "the node's virtual root", the same value as
 * Linux AT_FDCWD, so store and application paths work unchanged. */
#define VSR_SIM_ROOT (-100)

/* Test driver for executing the records defined by vsr-io.h. Calls (except
 * wake) belong to the owner thread. Errors are negative errno values.
 * Registered files and buffers are shared by all users of the driver.
 *
 * submit_and_wait normally takes every record, then waits for `want` ready
 * completions or `deadline_ns` (executor clock; VSR_NO_DEADLINE never). A
 * positive min_wait_ns allows an earlier return: at its end, one ready
 * completion suffices. want=0 with deadline_ns <= now never blocks.
 * The simulation records the wait instead of blocking; the Linux test
 * driver also returns early when a boundary short or CQ pressure leaves
 * pending SQ entries.
 *
 * *taken (taken may be NULL) counts the prefix accepted by the driver;
 * on the ring it counts placement, not SQ consumption. On success it is
 * count. On a retryable submission refusal, reoffer the untaken suffix,
 * except that PROVIDE runs in a prepass: all standalone PROVIDE records
 * have run if *taken > 0, none if it is 0. A chain is taken as a unit.
 * Some errors stop submissions permanently (e.g. programming errors, or
 * sticky -EIO if the kernel severs a chain). A fatal error does not promise
 * completion of every placed record or make I/O memory safe to reuse.
 * reap moves up to capacity posted completions to the caller.
 * now is the monotonic clock in nanoseconds, always below VSR_NO_DEADLINE.
 * random fills bytes from the driver's source: getrandom in the Linux test
 * driver, the seeded generator in simulation.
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

struct vsr_sim;

/*
 * Network faults. Sockets are ordered reliable byte streams, as TCP is, so a
 * fault is visible only as delay, a stall, a reset, or corrupted bytes.
 * Probabilities are per segment, where a segment is one SEND record's bytes.
 * Segments of one connection are delivered in order after their delay;
 * delays of different connections are independent, which reorders traffic
 * between peers freely. drop loses a segment silently: the connection stalls
 * and is reset once stall_reset_ns pass, as a real stack gives up. corrupt
 * flips one to three bits in flight, which the engine's CRCs must catch.
 * A partition (vsr_sim_partition) holds segments and prevents connection
 * attempts between two nodes. With partition_retransmit zero, open
 * connections stall then reset. Otherwise TCP directions with held segments
 * retry after 200 ms, doubling the wait on each miss up to the sending
 * socket's TCP_RTO_MAX_MS ceiling (default 120 s). Only a retry after heal
 * releases the bytes; retries do not exhaust. Random drops still stall and
 * reset. A node with no route to a peer sees CONNECT complete with
 * -EHOSTUNREACH after connect_timeout_ns, or -ECONNREFUSED at once when the
 * peer is up but nothing listens. split delivers a segment across two or
 * more receive completions at boundaries drawn at random, as a real stack
 * may, so that frame reassembly across completions and provided buffers is
 * exercised; it is not a fault, since the bytes and their order are intact.
 * Simplifications a caller may not rely on: LISTEN records its backlog but
 * never enforces it, so a connection attempt is queued however many wait
 * for an accept; and the SENDs parked on one socket complete in submission
 * order, which the contract permits but does not promise.
 */
struct vsr_sim_network_faults {
    uint32_t drop_ppm;
    uint32_t corrupt_ppm;
    uint32_t reset_ppm;
    uint32_t split_ppm;
    uint64_t delay_min_ns;
    uint64_t delay_max_ns;
    uint64_t stall_reset_ns;
    uint64_t connect_timeout_ns;
    uint32_t partition_retransmit;
};

/* Kinds of disk record, as bits. The vectored forms are READ and WRITE. PATH
 * is OPENAT, MKDIRAT, RENAMEAT, UNLINKAT, STATX and GETDENTS. */
enum vsr_sim_disk_op {
    VSR_SIM_DISK_READ = 1u << 0,
    VSR_SIM_DISK_WRITE = 1u << 1,
    VSR_SIM_DISK_FALLOCATE = 1u << 2,
    VSR_SIM_DISK_FSYNC = 1u << 3,
    VSR_SIM_DISK_PATH = 1u << 4
};

/*
 * Disk faults. Reads and writes complete after a latency drawn from the
 * range; fsync after its own range. bitrot_ppm is per block read: the block
 * is returned with flipped bytes and no error, so a checksum must catch it.
 * error_ppm is per operation, drawn when it completes: a transient -EIO with
 * no effect on the files and names, but for a failed FSYNC (below). error_ops
 * says which kinds it hits, a set of enum vsr_sim_disk_op; 0 means READ, WRITE,
 * FALLOCATE and FSYNC.
 * capacity_bytes bounds the node's disk (0: unbounded); a write or
 * fallocate past it fails with -ENOSPC, and enospc_ppm injects the same
 * failure at random. On crash, every written block that no completed fsync
 * covers persists independently with probability unsynced_keep_ppm
 * (1000000 keeps all, 0 keeps none); blocks that fsync covered, or that an
 * O_DSYNC or O_SYNC write wrote, always persist. Block granularity is
 * options.block_bytes.
 * An FSYNC of a file that fails loses the blocks written before it started
 * that are not durable yet, as Linux marks such pages clean: reads still
 * return them, but no FSYNC makes them durable any more, not even one already
 * in flight, and a crash always reverts them, whatever unsynced_keep_ppm says.
 * A block written again is an ordinary unsynced block.
 * The same probability applies to every create, rename and removal of a file
 * or directory until an FSYNC of its directory (either one, for a rename
 * between two) that started after the change completed has itself completed.
 * An FSYNC of the file does not cover its name. An FSYNC of the directory that
 * fails covers nothing and loses nothing: a later one covers the names. A lost
 * create takes the file with it, synced bytes included; a lost removal brings
 * the file back; a lost rename brings back the old name and the file it
 * replaced. A change that builds on a lost one, such as the
 * creation of a file in a directory whose own creation is lost, is lost with
 * it; a synced one makes those it builds on durable.
 * Nothing else changes, with two consequences: the file size is not rolled
 * back, so a torn append leaves the discarded blocks reading as zeros
 * inside the file rather than shortening it (a recovery must therefore
 * validate what it reads, not trust the size), and a WRITE whose latency
 * had not elapsed at the crash never reached the disk, so it is lost
 * entirely rather than torn.
 */
struct vsr_sim_disk_faults {
    uint64_t latency_min_ns;
    uint64_t latency_max_ns;
    uint64_t fsync_min_ns;
    uint64_t fsync_max_ns;
    uint64_t capacity_bytes;
    uint32_t bitrot_ppm;
    uint32_t error_ppm;
    uint32_t enospc_ppm;
    uint32_t unsynced_keep_ppm;
    uint32_t error_ops; /* Set of enum vsr_sim_disk_op; 0: all but PATH. */
};

/*
 * Clock faults. Each node's executor clock is the world clock plus a fixed
 * per-node offset drawn from [0, offset_max_ns] at creation and at every
 * restart; nodes share no clock assumptions, so any offset is legal. Timers
 * fire late by a jitter drawn from [0, jitter_max_ns], never early.
 */
struct vsr_sim_clock_faults {
    uint64_t offset_max_ns;
    uint64_t jitter_max_ns;
};

struct vsr_sim_faults {
    struct vsr_sim_network_faults network;
    struct vsr_sim_disk_faults disk;
    struct vsr_sim_clock_faults clock;
};

struct vsr_sim_options {
    uint64_t seed;
    uint32_t nodes;          /* Node indices are 0..nodes-1. */
    uint32_t block_bytes;    /* Torn-write and bit-rot granularity; 0 = 4096. */
    uint32_t file_slots;     /* Registered file table size per node executor. */
    uint32_t buffer_regions; /* Registered buffer table size per node. */
    struct vsr_sim_faults faults;
    /* A positive TCP zero-copy SEND's NOTIF waits this long after its
     * accepted bytes arrive, unless reverse traffic ACKs them sooner.
     * Zero selects 40 ms. Applies to same-node TCP as well. */
    uint64_t delayed_ack_ns;
};

/*
 * Trace hook. Called synchronously from inside world calls with a borrowed
 * event; the callback must not call back into the world. Test-only.
 */
enum vsr_sim_trace_kind {
    VSR_SIM_TRACE_SUBMIT,   /* node, user_data, opcode */
    VSR_SIM_TRACE_COMPLETE, /* node, user_data, result */
    VSR_SIM_TRACE_DELIVER,  /* node (receiver), peer, bytes */
    VSR_SIM_TRACE_DROP,     /* node (sender), peer, bytes */
    VSR_SIM_TRACE_CORRUPT,  /* node (receiver), peer, bytes */
    VSR_SIM_TRACE_RESET,    /* node, peer */
    VSR_SIM_TRACE_BITROT,   /* node, offset in bytes */
    VSR_SIM_TRACE_TORN,     /* node, offset: a block discarded at crash */
    VSR_SIM_TRACE_CRASH,    /* node */
    VSR_SIM_TRACE_RESTART,  /* node */
    VSR_SIM_TRACE_CLOCK     /* now advanced; bytes = new world clock */
};

struct vsr_sim_trace_event {
    uint32_t kind; /* enum vsr_sim_trace_kind */
    uint32_t node;
    uint32_t peer;
    uint32_t opcode;
    uint64_t user_data;
    int64_t result;
    uint64_t bytes;
    uint64_t now_ns;
};

struct vsr_sim_trace {
    void *ctx;
    void (*event)(void *ctx, const struct vsr_sim_trace_event *event);
};

/* Allocates the world. Returns 0, -EINVAL for bad options, or -ENOMEM. */
int vsr_sim_create(const struct vsr_sim_options *options, struct vsr_sim **out);
/* Frees everything, including every executor handle ever returned. */
void vsr_sim_destroy(struct vsr_sim *sim);
/* NULL disables tracing. */
void vsr_sim_set_trace(struct vsr_sim *sim, const struct vsr_sim_trace *trace);
/* Replaces the fault model from the next event on; not retroactive. A node
 * with disk faults of its own keeps them. */
void vsr_sim_set_faults(struct vsr_sim *sim,
                        const struct vsr_sim_faults *faults);
/* Gives the node's disk a copy of these faults in place of the world's, from
 * the next event on; NULL returns it to the world's. They outlive a crash and
 * restart of the node. A bad node index is a no-op. */
void vsr_sim_set_node_disk(struct vsr_sim *sim, uint32_t node,
                           const struct vsr_sim_disk_faults *faults);
/*
 * Hangs the node's disk (hung != 0) or ends the hang (0). While it hangs, no
 * data or path record that reached the disk completes, those in flight
 * included, and none is a pending event for vsr_sim_advance. A record refused
 * when it starts, for a bad argument or descriptor, still completes at once,
 * as does CLOSE. Once the hang ends, each record applies its effect and
 * completes when its drawn latency has elapsed, at once if it already has; its
 * faults are judged then, with those in force at that time. The rest of the
 * node and the other nodes go on meanwhile. A crash ends the hang, and loses
 * the records like any in flight. A disk hung while its node is down is hung
 * when the node restarts. A bad node index is a no-op.
 */
void vsr_sim_disk_hang(struct vsr_sim *sim, uint32_t node, int hung);
/*
 * Hangs the records of the node's disk whose op is in ops, a set of
 * enum vsr_sim_disk_op; 0 ends the hang. Otherwise as vsr_sim_disk_hang,
 * which is this call with every op or none. A record whose op is not in the
 * set completes as on a disk that doesn't hang. A call replaces the set: a
 * held record whose op leaves it completes as at the end of a hang, and one
 * whose op stays in it stays held.
 */
void vsr_sim_disk_hang_ops(struct vsr_sim *sim, uint32_t node, uint32_t ops);

/*
 * The node's current executor handle. Its now is the node's skewed clock;
 * its random draws from the world generator. Valid until the node crashes.
 * Calling any operation through a handle invalidated by a crash aborts the
 * process: that is a harness bug, never a scenario. A bad node index gives
 * a handle with NULL ops; a crashed node gives its invalidated handle until
 * vsr_sim_restart. The executor implements the contract of
 * docs/design/io/uring.md, "The executor contract"; in particular a CLOSE
 * never completes the records pending on the descriptor, which keep the socket
 * or file alive until they complete or are cancelled, and unregistering a
 * buffer ring under a pending receive terminates it with -ENOBUFS at its
 * next delivery.
 */
struct vsr_io_executor vsr_sim_executor(struct vsr_sim *sim, uint32_t node);

/* Register through the same node tables the executor uses. The registrar
 * has the same lifetime and bad-node/stale-handle behavior as the executor:
 * obtain it anew after restart. The caller supplies options.seed separately,
 * e.g. by drawing from the node executor's random at each engine init. */
struct vsr_io_registrar vsr_sim_registrar(struct vsr_sim *sim, uint32_t node);

/*
 * Scheduling. vsr_sim_ready reports whether the node's last recorded wait is
 * satisfied: at least `want` completions are reapable, or min_wait_ns has
 * elapsed with one or more, or its deadline passed, or it was woken, or it
 * never waited. vsr_sim_advance delivers every completion, segment, and
 * timer due at the current world clock and returns their count; when nothing
 * is due anywhere it moves the clock to the earliest pending event or node
 * wake time (a deadline, or the end of min_wait_ns with a completion queued)
 * and returns 0; when there is neither it returns -1, meaning only a harness
 * action or a wake can make progress. A cancelled or superseded timer
 * (TIMEOUT_UPDATE or an earlier NOTIF), a segment a partition or stall holds,
 * a cancelled TCP retry, the events of a freed connection, the records of a
 * hung disk, and the events of a crashed node are not pending: they neither
 * count nor move the clock.
 * The harness pattern is: run every ready node's iteration, then advance.
 * A node that is ready is run before the clock moves, so a node never
 * misses its own deadline by more than the clock jitter it configured.
 */
int vsr_sim_ready(const struct vsr_sim *sim, uint32_t node);
int vsr_sim_advance(struct vsr_sim *sim);
uint64_t vsr_sim_now(const struct vsr_sim *sim); /* World clock, ns. */
/* Number of the node's records not yet finished: submitted and without their
 * last completion (a multishot record until it terminates, a zero-copy send
 * until its NOTIF). 0 for a crashed node or a bad index. */
uint32_t vsr_sim_inflight(const struct vsr_sim *sim, uint32_t node);

/*
 * Addresses are raw socket addresses as in vsr-io.h. Every node owns one
 * canonical AF_INET address; a socket bound to it, to the unspecified address
 * or to 127.0.0.0/8 on a port and listening is what a dial of
 * vsr_sim_address(node, port) reaches. AF_UNIX names, pathname or abstract,
 * live in a namespace private to each node, as on a real host: a connection
 * to one reaches only a listener on the same node. A SOCKET of another
 * family, or an address of another family on an AF_INET socket, completes
 * with -EAFNOSUPPORT; on an AF_UNIX socket, with -EINVAL.
 */
struct vsr_io_address vsr_sim_address(const struct vsr_sim *sim, uint32_t node,
                                      uint16_t port);

/* Symmetric partition control; cut != 0 severs, 0 heals. vsr_sim_isolate is
 * a partition between node and every other node. vsr_sim_reset resets every
 * open connection between the two nodes once, at the current clock. */
void vsr_sim_partition(struct vsr_sim *sim, uint32_t a, uint32_t b, int cut);
void vsr_sim_isolate(struct vsr_sim *sim, uint32_t node, int cut);
void vsr_sim_reset(struct vsr_sim *sim, uint32_t a, uint32_t b);

/*
 * Crash and restart. Crash verifies the ownership of every buffer the
 * node's executor still references (see above), then drops every in-flight
 * operation of the node without a completion, delivers nothing more to it,
 * closes its sockets so peers see resets, drops its registered files,
 * buffers, and rings, applies the model of unsynced writes and names (see
 * struct vsr_sim_disk_faults) to its disk, and invalidates its executor
 * and registrar handles. The disk contents that survive are the node's until
 * vsr_sim_destroy. Restart draws a fresh clock offset and returns a fresh
 * handle over that disk. Restarting a node that has not crashed, or a bad
 * node index, returns a handle with NULL ops and changes nothing; crashing a
 * crashed node or a bad index is a no-op.
 */
void vsr_sim_crash(struct vsr_sim *sim, uint32_t node);
struct vsr_io_executor vsr_sim_restart(struct vsr_sim *sim, uint32_t node);
int vsr_sim_alive(const struct vsr_sim *sim, uint32_t node);

/*
 * Disk inspection for oracles. Paths are the node's, relative to its root,
 * as the engine and application name them. Reads return the bytes that a
 * read through the executor would return now, including unsynced writes,
 * without faults. corrupt flips bytes in place and does not wait for a
 * crash. Directory listing is by index, in name order; a name buffer of at
 * least VSR_SIM_NAME_BYTES receives the entry name, NUL-terminated, and a
 * smaller one that cannot hold it is -EINVAL; an index past the last entry
 * is -ENOENT. A file function on a directory is -EISDIR, a directory
 * function on a file -ENOTDIR.
 */
#define VSR_SIM_NAME_BYTES 256u

int vsr_sim_file_size(const struct vsr_sim *sim, uint32_t node,
                      const char *path, uint64_t *size);
int vsr_sim_file_read(const struct vsr_sim *sim, uint32_t node,
                      const char *path, uint64_t offset, void *bytes,
                      size_t size, size_t *read);
int vsr_sim_file_corrupt(struct vsr_sim *sim, uint32_t node, const char *path,
                         uint64_t offset, size_t size);
/* The bytes that a crash that keeps nothing unsynced would leave in the file:
 * each block's durable copy, and zeros where a block has none, up to the
 * file's current size. The synced bytes need not form a prefix. It says
 * nothing of the name, which such a crash loses, and the file with it, while
 * no FSYNC of the directory covers its creation. */
int vsr_sim_file_read_durable(const struct vsr_sim *sim, uint32_t node,
                              const char *path, uint64_t offset, void *bytes,
                              size_t size, size_t *read);
int vsr_sim_dir_count(const struct vsr_sim *sim, uint32_t node,
                      const char *path, uint32_t *count);
int vsr_sim_dir_entry(const struct vsr_sim *sim, uint32_t node,
                      const char *path, uint32_t index, char *name,
                      size_t name_size, uint64_t *size);

/*
 * Deterministic choices for the harness, drawn from the same generator as
 * the faults, so a scenario replays from its seed alone as long as the
 * harness consumes choices in a fixed order. random_below(0) returns 0.
 */
uint64_t vsr_sim_random(struct vsr_sim *sim);
uint64_t vsr_sim_random_below(struct vsr_sim *sim, uint64_t bound);

#endif /* VSR_SIM_H */
