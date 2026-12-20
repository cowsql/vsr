#ifndef VSR_TEST_IO_WORLD_H
#define VSR_TEST_IO_WORLD_H

#include "io/slots.h"
#include "lib/faulty_executor.h"
#include "lib/pure_executor.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * A world of engines for integration, regression and seeded I/O tests
 * (docs/design/testing.md): up to IOW_NODES nodes, each one process-like
 * engine (struct vsr_io) running real cores (vsr_init) with real stores.
 * The harness drives the engine primitives and executes their records.
 *
 * Backends. IOW_SIM: one simulated world (vsr-sim.h); every node's executor
 * is its handle, time is virtual, runs replay from the seed; its blocks are
 * of 512 bytes, or of any power of two up to 4096 with iow_open_sim_sized.
 * IOW_URING: one io_uring per node in this thread, abstract AF_UNIX
 * addresses, a temporary directory for the stores with 4096-byte blocks,
 * real time; each iteration submits without blocking and an idle round
 * sleeps at most a millisecond.
 *
 * Test driver stack, also used for the engine's lifecycle registration:
 *   pure_executor (armed around vsr_io_complete, poll, submit, prepare and
 *                  vsr_io_node_set, authorize and close: any registrar call
 *                  there aborts, decisions/pure-engine-primitives)
 *   hook          (the harness's targeted faults: fail or hold the records
 *                  a rule matches, fail a submission, count provisions)
 *   faulty_executor (optional, seeded rates, tests/lib/faulty_executor.h)
 *   base          (the sim handle or the ring)
 *
 * The caller of each replica (struct iow_app) is the digest application, whose
 * state is deterministic. Its COMMANDs are from 8 bytes (the request's number)
 * up to IOW_COMMAND_MAX (iow.request_bytes, within the replica's
 * command_bytes; iow_largest_command gives the largest a slab carries); the
 * bytes past the number are a window of one shared read-only pattern at an
 * offset drawn from the client and number, so they differ from request to
 * request and no lease holds them. Every COMMAND, all of its bytes, folds
 * into a 64-bit digest whose value after the command is its result, and its
 * results are 8 bytes, so replies, applies and installs can be
 * checked against one history per cluster (the digest at every op, the
 * first time any replica reaches it). It answers every forwarded op: APPLY,
 * READ_READY, REPLY, the snapshot ops (CAPTURE puts the digest in the
 * manifest; INSTALL takes it back; FETCH completes with the task's
 * checkpoint, at once or after pulling the source application's image over
 * a caller stream), and keeps accepted leases until their RELEASE op. It
 * holds an image per snapshot id from CAPTURE or FETCH to DROP, or, when no
 * SNAPSHOT_SYNC came for a captured one, to the next CAPTURE. An INSTALL, like
 * the checkpoint a full member's recovery names, must find its image held
 * (oracle W7), but for one that the test took with
 * iow_image_fault.
 *
 * iow.application runs a struct mem_application (tests/lib/memory_cluster.h)
 * on top, such as tests/lib/kv_application.c's: every entry goes to its
 * apply, whose code and bytes are the entry's result in place of the digest,
 * while the digest still folds every COMMAND and the manifest still carries
 * it. CAPTURE keeps the application's image in the world under its snapshot
 * id; whether a replica holds that image is oracle W7's, as above, and an
 * INSTALL gives it back to the application, or resets it at genesis.
 *
 * Crashes: iow_crash abandons the node's engine memory after vsr_sim_crash
 * (or the ring's deinit), never calling the engine again, as a process
 * crash would, resets the application's state, and drops the images that no
 * SNAPSHOT_SYNC completed OK for; iow_restart gives the node a new executor
 * and engine (on the other memory bank, so a ring still tearing down never
 * shares pages with the new one) with the world's node table and
 * authorizations, and the test re-attaches its replicas with RECOVER.
 * iow_watch stops the loop at a record of one node's engine, so a test can
 * crash it there.
 *
 * Streams: a request that starts with IOW_STREAM_MAGIC names a pattern the
 * source writes (seeded bytes, BUFFERS or FILE writes of `piece` bytes,
 * an early CLOSE status, a refused SERVE); the requester verifies every
 * byte against the pattern. The application's snapshot fetch is one such
 * stream (kind APPSNAP).
 *
 * Every function CHECKs its preconditions and aborts on a harness misuse.
 * IOW_TRACE=1 in the environment prints the simulation's trace and every
 * iteration.
 */

#define IOW_NODES 7u
#define IOW_REPLICAS 2u  /* Per node. */
#define IOW_MEMBERS 5u   /* Per membership. */
#define IOW_LEASES 192u  /* Caller leases per replica. */
#define IOW_PENDING 256u /* Events waiting for a submit, per node. */
#define IOW_SNAPSHOTS 16u
#define IOW_STREAMS 8u           /* Harness streams per node, each role. */
#define IOW_STREAM_BYTES 262144u /* 256 KiB */
#define IOW_STREAM_WRITES 64u
#define IOW_FILE_BYTES 65536u /* 64 KiB */
#define IOW_BATCH 64u         /* Records per iteration. */
#define IOW_HISTORY 8192u     /* Ops tracked per cluster. */
#define IOW_CLUSTERS 8u
#define IOW_RULES 8u
#define IOW_MARKS 64u
#define IOW_HELD 256u
#define IOW_COMMAND_MAX 65536u /* Largest command iow.request_bytes may ask. */
#define IOW_BODY_MAX 256u      /* Bytes iow_submit_request's body may have. */
#define IOW_RESULT_MAX 64u     /* Bytes of an application's result per entry. */
#define IOW_OWNER 0x5Au
#define IOW_APP_OWNER 0x33u
#define IOW_FILE_SLOT_BASE 8u
#define IOW_REGION_BASE 2u
#define IOW_GROUP 1u
#define IOW_CALLER_SLOT 4u /* The caller's own file, below the engine's. */
#define IOW_ROOT_SLOT 5u   /* iow_sync_root's and iow_make_file's. */
#define IOW_MS UINT64_C(1000000)
#define IOW_STREAM_MAGIC UINT32_C(0x53574F49) /* "IOWS" */
#define IOW_FILE_SEED UINT64_C(0xF11E)
#define IOW_APPSNAP_BYTES 20000u

enum iow_backend { IOW_SIM, IOW_URING };

/* A caller lease and the graph it covers, kept until the RELEASE op. A
 * COMMAND's body is spans[0] over `bytes`, its 8-byte number, and spans[1]
 * into the world's one read-only command pattern: the lease holds none of
 * the command's other bytes, whatever IOW_COMMAND_MAX is. A CAPTURE's
 * manifest is spans[0] over the 16 `bytes`. The body that iow_submit_request
 * copies and an APPLY's results are in a table of io_world.c, by lease. */
struct iow_lease {
    uint64_t id; /* 0: free. */
    struct vsr_request request;
    struct vsr_blob blob;
    struct vsr_span spans[2];
    unsigned char bytes[16];
    struct vsr_applied applied;
    struct vsr_value values[16];
    struct vsr_span result_spans[16];
    struct vsr_checkpoint checkpoint;
    struct vsr_membership membership;
    struct vsr_member members[IOW_MEMBERS];
    struct vsr_read_barrier barrier;
};

/* A lease holds no command bytes: its size doesn't follow IOW_COMMAND_MAX. */
_Static_assert(sizeof(struct iow_lease) <= 1536,
               "a lease holds no command bytes");

/* The image that iow.application captured under an id, kept until iow_close. */
struct iow_image {
    struct vsr_id cluster;
    struct vsr_id id;
    void *bytes;
    size_t size;
};

/* An image the application holds. */
struct iow_snapshot {
    bool used;
    bool captured; /* By a CAPTURE, and no SNAPSHOT_SYNC came yet. */
    bool synced;   /* A SNAPSHOT_SYNC completed OK: a crash keeps it. */
    int32_t fault; /* iow_image_fault's: not held, and what INSTALL says. */
    struct vsr_id id;
    uint64_t op;
    uint64_t digest;
};

/* The application's fetch of a snapshot image, over a caller stream. */
struct iow_fetch {
    bool active;
    uint64_t op;                             /* The core's FETCH op. */
    const struct vsr_checkpoint *checkpoint; /* The task's, pinned. */
    uint64_t cookie;
    uint64_t digest; /* From the manifest: the image's seed. */
};

struct iow_node;
struct mem_application; /* tests/lib/memory_cluster.h */

struct iow_app {
    struct iow_node *node;
    struct vsr_io_replica *replica;
    uint32_t index;
    bool attached;
    struct vsr_membership seed;
    struct vsr_member members[IOW_MEMBERS];
    struct vsr_io_replica_options options;
    char path[256];
    struct iow_lease leases[IOW_LEASES];
    uint64_t next_route;
    /* Observations. */
    uint32_t statuses;
    struct vsr_status status;
    uint32_t stopped_statuses; /* STATUS ops reporting STOPPED. */
    uint64_t replies;
    uint64_t replies_ok;
    uint64_t replies_executed;
    uint32_t last_reply_status;
    uint32_t reply_statuses[16]; /* By enum vsr_reply_status. */
    uint64_t applies;
    uint64_t applied_entries;
    uint64_t releases;
    uint64_t captures;
    uint64_t fetches;
    uint64_t fetches_ok;
    uint64_t installs;
    uint64_t image_faults;   /* Those iow_image_fault made fail. */
    struct vsr_id installed; /* The last INSTALL's checkpoint; zero: none. */
    uint64_t syncs;
    uint64_t drops;
    uint64_t read_ready;
    uint64_t sync_ns;   /* World time of the last SNAPSHOT_SYNC seen. */
    uint64_t failed_ns; /* World time of the first STATUS with a failure. */
    /* What the store recovered, once it is READY under RECOVER. */
    bool recovered;
    uint64_t recovered_sequence;        /* 0: an empty log. */
    struct vsr_id recovered_checkpoint; /* Zero: none. */
    uint64_t recovered_checkpoint_op;
    /* The state machine. */
    uint64_t digest;
    uint64_t applied_op;
    uint64_t commands; /* Executed by this incarnation. */
    const struct mem_application *application; /* iow.application at the
                                                  attach. */
    void *state; /* iow.application's state of this replica; NULL with the
                    digest application. Valid while the replica is attached,
                    and at genesis after a crash. */
    struct iow_snapshot snapshots[IOW_SNAPSHOTS];
    struct iow_fetch fetch;
    /* Behaviour. */
    bool hold_apply;     /* Keep APPLY completions back. */
    uint64_t held_apply; /* Its op id, 0 none. */
    const struct vsr_apply *held_data;
    bool fetch_by_stream;   /* Pull the image before completing FETCH. */
    int32_t capture_status; /* Answer CAPTURE with this (OK: normal). */
    int32_t fetch_status;   /* Answer FETCH with this (OK: normal). */
    int32_t sync_status;    /* Answer SNAPSHOT_SYNC with this (OK: normal). */
    bool check_history;     /* Compare digests with the cluster's. */
};

enum iow_stream_kind { IOW_STREAM_PATTERN, IOW_STREAM_APPSNAP };

/* A harness stream request, as its bytes. */
struct iow_stream_request {
    uint32_t magic;
    uint32_t kind;       /* enum iow_stream_kind */
    uint64_t seed;       /* PATTERN: the bytes' seed. */
    uint64_t length;     /* PATTERN: bytes to send. */
    uint64_t stop;       /* PATTERN: CLOSE after this many (<= length). */
    uint32_t piece;      /* PATTERN: bytes per WRITE. */
    uint32_t write_kind; /* enum vsr_io_write_kind */
    int32_t close_status;
    int32_t refuse; /* Nonzero: complete the SERVE with it. */
    uint32_t hold;  /* Nonzero: never CLOSE (the stream stays open). */
    uint32_t reserved;
    struct vsr_id snapshot; /* APPSNAP. */
    struct vsr_id cluster;  /* APPSNAP. */
    uint64_t replica;       /* APPSNAP. */
};

/* A requester's stream, by cookie. */
struct iow_rstream {
    bool used;
    uint64_t cookie;
    struct iow_stream_request request; /* Pinned until END (the lease covers
                                          it). */
    struct vsr_io_stream_open open;
    uint64_t seed;
    uint64_t received;
    uint32_t data_ops;
    bool mismatch; /* A byte differed from the pattern, or an offset. */
    bool ended;
    int32_t status;
    uint64_t end_bytes;
    struct iow_app *app; /* An application fetch, else NULL. */
};

/* A source's stream, by handle. */
struct iow_sstream {
    bool used;
    uint64_t handle;
    uint32_t kind;
    uint64_t seed;
    uint64_t length;
    uint64_t stop; /* Bytes written before the CLOSE. */
    uint32_t piece;
    uint32_t write_kind;
    int32_t close_status;
    bool hold; /* Never CLOSE. */
    bool accepted;
    bool closed; /* CLOSE submitted. */
    uint64_t queued;
    uint32_t writes;  /* WRITE events accepted. */
    uint32_t written; /* WRITTEN ops seen. */
    bool ended;
    int32_t status;
    uint64_t end_bytes;
    uint64_t serve_op;     /* A SERVE held back, 0 none. */
    unsigned char *buffer; /* [IOW_STREAM_BYTES] the pattern bytes. */
    struct vsr_io_stream_write descriptors[IOW_STREAM_WRITES];
    struct vsr_span spans[IOW_STREAM_WRITES];
};

/* Targeted faults (the hook): a rule matches submitted records; its action
 * applies to the completions of the records it marked. */
enum iow_action {
    IOW_FAIL,         /* Every completion of the record carries `result`. */
    IOW_FAIL_CHAINED, /* The record is made to fail in the kernel before
                         it does anything (a FILES_UPDATE beyond the table,
                         a SOCKET of no family, a CANCEL of no record, any
                         other record on descriptor -1), so its LINK chain
                         is cancelled as a real failure's is; its own
                         completion then carries `result`, but a record
                         its chain cancelled keeps -ECANCELED. */
    IOW_HOLD          /* Completions kept until iow_release_held. */
};

typedef bool (*iow_match)(void *ctx, const struct vsr_io_sqe *sqe);

struct iow_rule {
    iow_match match;
    void *ctx;
    uint32_t action;
    int32_t result;
    uint32_t count; /* Records left to mark; 0: the rule is spent. */
    uint32_t hits;
};

struct iow_mark {
    uint64_t user_data;
    uint32_t action;
    int32_t result;
};

struct iow_hook {
    struct vsr_io_executor inner;
    struct iow_rule rules[IOW_RULES];
    struct iow_mark marks[IOW_MARKS];
    uint32_t marks_count;
    struct vsr_io_cqe held[IOW_HELD];
    uint32_t held_count;
    bool holding; /* Keep matching completions back. */
    bool reverse; /* Release the held completions newest first. */
    /* While nonzero, refuses every call that carries an engine record
     * with this errno, after taking fail_take records (iow_fail_submit). */
    int fail_submit;
    uint32_t fail_take;
    uint32_t refused; /* Calls the fault refused. */
    uint32_t submits;
    uint32_t provides; /* PROVIDE records submitted. */
    struct vsr_io_sqe batch[256];
};

struct iow_node {
    uint32_t index;       /* Node id index + 1. */
    uint32_t bank;        /* Memory bank of the current engine. */
    uint32_t incarnation; /* Engines this node has had. */
    bool open;            /* The loop runs it. */
    bool crashed;
    bool use_faulty;
    bool busy; /* The last iteration did something. */
    struct vsr_io *io;
    struct vsr_io_executor base;
    struct faulty_executor *faulty; /* NULL: none. */
    struct faulty_executor_options faulty_options;
    struct iow_hook hook;
    struct pure_executor pure;
    struct vsr_io_executor ex; /* Wrapped driver for the caller. */
    void *ring_memory;
    struct vsr_io_options options;
    struct vsr_io_address address;
    struct iow_app apps[IOW_REPLICAS];
    struct vsr_io_event pending[IOW_PENDING];
    uint32_t pending_count;
    uint32_t pending_priority; /* Length of the CORE COMPLETE/STOP prefix. */
    uint32_t hold_ops;         /* Poll with capacity 0 while set. */
    uint64_t deadline; /* The last prepare's, for the ring's idle wait. */
    uint32_t spins;    /* Idle iterations in a row with a past deadline. */
    /* Refused records, offered again first and alone; consecutive refusals
     * and, on rings, the end of the backoff. */
    struct vsr_io_sqe kept[IOW_BATCH];
    uint32_t kept_count;
    uint32_t refusals;
    uint64_t retry_at;
    /* Rails. */
    uint32_t held_data_count;
    struct iow_rstream rstreams[IOW_STREAMS];
    struct iow_sstream sstreams[IOW_STREAMS];
    uint64_t stream_serves;
    uint64_t stream_ends;
    uint64_t stream_data;
    uint64_t stream_written;
    uint64_t handshakes;
    uint64_t links_wanted;
    uint64_t held_data[IOW_PENDING];
    uint64_t foreign; /* Completions of the caller's own records. */
    uint64_t foreign_user_data;
    int32_t foreign_result;
    bool foreign_seen;
    bool hold_serve; /* Leave STREAM_SERVE unanswered. */
    bool hold_data;  /* Keep STREAM_DATA completions back. */
    bool file_ready; /* The caller's pattern file exists at its slot. */
};

struct iow_authorization {
    struct vsr_id cluster;
    uint64_t replica;
    uint64_t node;
};

struct iow_history {
    bool used;
    struct vsr_id cluster;
    uint64_t digest[IOW_HISTORY];
    unsigned char known[IOW_HISTORY];
    /* The request that the first replica to apply the op executed: iow_client's
     * n, 0 for none, and its number. */
    uint64_t client[IOW_HISTORY];
    uint64_t number[IOW_HISTORY];
};

struct iow_reply_record {
    struct vsr_id cluster;
    struct vsr_id client;
    uint64_t number;
    uint64_t op;
    uint64_t result; /* A hash of its code and bytes. */
};

/* Sees each record event of the watched node's engine: a SUBMIT or a
 * COMPLETE of the simulation's trace. It runs inside the world's calls, so
 * it only notes the event; true halts the loop. */
typedef bool (*iow_event)(void *ctx, const struct vsr_sim_trace_event *event);

/* Sees every REPLY: the application that got it, the route it answers (what
 * iow_request returned) and the reply, borrowed for the call. */
typedef void (*iow_reply)(struct iow_app *app, uint64_t route,
                          const struct vsr_reply *reply);

/* Sees each READ_READY, with the application at fence->applied, before the
 * op completes; the fence is borrowed for the call. */
typedef void (*iow_read_ready)(struct iow_app *app,
                               const struct vsr_read_fence *fence);

/* Sees a node right after each of its iterations in iow_round, so a test can
 * check what must hold at every moment (an engine's stats). */
typedef void (*iow_iterated)(struct iow_node *n);

struct iow_watch {
    iow_event event; /* NULL: off. */
    void *ctx;
    uint32_t node;
    bool halted;
};

struct iow_world {
    uint32_t backend; /* enum iow_backend */
    uint64_t seed;
    uint32_t nodes;
    struct vsr_sim *sim;
    struct vsr_sim_options sim_options;
    char directory[64]; /* IOW_URING: the stores' root, iow.<pid>.XXXXXX. */
    struct iow_node node[IOW_NODES];
    uint64_t incarnation;
    /* Defaults for the replicas attached next. */
    uint32_t durability;
    struct vsr_limits limits;
    struct vsr_io_store_options store;
    uint64_t heartbeat_ns;
    uint64_t view_timeout_ns;
    uint64_t retry_ns;
    uint64_t transfer_timeout_ns;
    uint64_t checkpoint_interval;
    const struct mem_application *application; /* NULL: the digest application.
        Read at each attach: a replica attached while it is set runs it. */
    uint32_t segments; /* Slots of every log, which then can't grow. 0: as few
                          as an attach takes, and up to 8. */
    uint32_t max_entries; /* Of every log; 0: 256. */
    /* Defaults for the engines opened next. */
    struct vsr_io_limits io_limits;
    uint32_t block_bytes;
    uint64_t handshake_timeout_ns;
    uint32_t stream_chunk_bytes;
    uint32_t request_bytes; /* Bytes of every COMMAND iow_make_request builds:
                               8 (the number) when 0, else up to
                               IOW_COMMAND_MAX and up to the replica's
                               command_bytes, the rest a pattern drawn from
                               the client and number. */
    /* The mesh, re-applied at every restart. */
    struct iow_authorization authorizations[32];
    uint32_t authorizations_count;
    /* Oracles. */
    struct iow_history history[IOW_CLUSTERS];
    struct iow_reply_record replies[4096];
    uint32_t replies_count;
    struct iow_image *images;
    uint32_t images_count;
    uint64_t rounds;
    bool trace;
    struct iow_watch watch;
    iow_reply reply;           /* NULL: none. */
    iow_read_ready read_ready; /* NULL: none. */
    iow_iterated iterated;     /* NULL: none. */
};

extern struct iow_world iow;

/* The world. iow_open_sim takes the network, disk and clock faults of the
 * simulation (NULL: small latencies, no faults), with 512-byte blocks;
 * iow_open_uring returns false when no ring can be made (the caller
 * skips). */
void iow_open_sim(uint32_t nodes, uint64_t seed,
                  const struct vsr_sim_faults *faults);
/* As iow_open_sim, with the world's block size (a power of two from 512 to
 * 4096) in place of 512. */
void iow_open_sim_sized(uint32_t nodes, uint64_t seed,
                        const struct vsr_sim_faults *faults,
                        uint32_t block_bytes);
/* As iow_open_sim_sized, with a caller-selected TCP delayed ACK interval
 * (0 takes the simulator default of 40 ms rather than the harness's 1 ns). */
void iow_open_sim_with_ack(uint32_t nodes, uint64_t seed,
                           const struct vsr_sim_faults *faults,
                           uint32_t block_bytes, uint64_t delayed_ack_ns);
bool iow_open_uring(uint32_t nodes, uint64_t seed);
void iow_close(void);
/* The slots of the smallest log that an attach takes, at the world's limits
 * and block size. */
uint32_t iow_smallest_segments(void);
/* The largest command a request may carry with the world's current
 * io_limits.slab_bytes, block size and limits, and in *message_bytes the
 * message_bytes that it needs; changes nothing. The command and
 * message_bytes, which must hold the command and a manifest, are raised
 * together: the command is the largest for which a frame of that
 * message_bytes fits one slab and the store's check passes (its record
 * within the slab less two blocks, the log room), at most IOW_COMMAND_MAX;
 * a slab's bytes go to the message as well as the command, so this is the
 * largest that fits both. 0 when not even an 8-byte command fits.
 * pinned_payload_bytes is the caller's to raise. */
uint32_t iow_largest_command(uint32_t *message_bytes);

/* Engines. iow_engine_options fills the defaults (world fields above);
 * iow_node_open_with takes the caller's, setting registrar and seed at init. */
struct vsr_io_options iow_engine_options(struct iow_node *n);
struct iow_node *iow_node_open(uint32_t index);
struct iow_node *iow_node_open_with(uint32_t index,
                                    const struct vsr_io_options *options);
/* The faulty executor under the hook, from the node's next executor on
 * (call before iow_node_open or iow_restart). */
void iow_node_faulty(uint32_t index, const struct faulty_executor_options *o);
/* Every node knows every other's address (nodes [0, count)) and authorizes
 * (cluster, replica r) as node r for r in [1, count]; kept in the world
 * and re-applied at restarts. */
void iow_mesh(uint32_t count, struct vsr_id cluster);
void iow_authorize(struct vsr_id cluster, uint64_t replica, uint64_t node);
/* STOP, detach and close are the test's; iow_close_node closes an engine
 * with no replica attached and deinits it. */
void iow_close_io(struct iow_node *n);
void iow_close_node(struct iow_node *n);
bool iow_node_closed(void *node);

/* Crash: the executor goes (vsr_sim_crash, or the ring's deinit) and the
 * engine's memory is abandoned; restart: a new executor and engine. */
void iow_crash(struct iow_node *n);
void iow_restart(struct iow_node *n);
/* The application of a crashed node loses its image of snapshot `id`
 * (VSR_IO_NOT_FOUND) or finds it damaged (VSR_IO_CORRUPT): every INSTALL of it
 * answers with `status`, after another crash too, until a FETCH brought it. */
void iow_image_fault(struct iow_app *app, struct vsr_id id, int32_t status);
/* Simulation: `event` sees every record the node's engine submits and every
 * completion of one, until iow_watch_end. Once it returned true the loop
 * halts as soon as it has control: iow_round returns right after the
 * iteration that submitted the record, or right after the world queued the
 * completion, before the engine reaps it. iow_run_until and iow_run_for
 * then return at once, and the test looks at iow.watch.halted. The caller's
 * own records are not events. */
void iow_watch(struct iow_node *n, iow_event event, void *ctx);
void iow_watch_end(void);

/* Replicas. The directory is `c<cluster>-r<replica>` (plus `-<generation>`
 * for a generation above zero, a disk that lost its contents), made when
 * the mode is not RECOVER. */
void iow_replica_options(struct iow_app *app, struct vsr_id cluster,
                         uint64_t replica, uint32_t members, uint32_t mode,
                         uint32_t generation);
/* Between iow_replica_options and iow_attach_with: the options' seed is a copy
 * of `seed` (any epoch, ids, roles and f; at most IOW_MEMBERS members) in place
 * of members 1..members at epoch 0. The caller's may change at once. */
void iow_replica_seed(struct iow_app *app, const struct vsr_membership *seed);
struct iow_app *iow_attach(struct iow_node *n, uint32_t r,
                           struct vsr_id cluster, uint64_t replica,
                           uint32_t members, uint32_t mode);
struct iow_app *iow_attach_with(struct iow_node *n, uint32_t r);
void iow_stop(struct iow_app *app);
/* Completes the APPLY the application held (hold_apply). */
void iow_complete_held_apply(struct iow_app *app);
void iow_detach(struct iow_app *app);
bool iow_app_normal(void *app);
bool iow_app_stopped(void *app);
struct vsr_id iow_cluster(uint64_t n);
struct vsr_id iow_client(uint64_t n);

/* Events. Queue CORE COMPLETE and STOP before ordinary events, FIFO within
 * each group. Queueing STOP cancels unaccepted ordinary CORE events for that
 * replica, reclaiming their caller-owned leases. */
void iow_queue(struct iow_node *n, const struct vsr_io_event *event);
void iow_core_event(struct iow_app *app, uint32_t type, int32_t status,
                    uint64_t id, const void *data, uint64_t lease);
/* A COMMAND of client `client`, number `number`, of iow.request_bytes;
 * returns its route. iow_make_request builds the event without queueing
 * it (its lease is the caller's until the engine takes the event). */
uint64_t iow_request(struct iow_app *app, uint64_t client, uint64_t number);
/* Submits `request`, a COMMAND whose body is a struct vsr_blob of at most
 * IOW_BODY_MAX bytes, to app's replica. The request and every byte of its
 * body are copied into a lease, so the caller's may change at once. Returns
 * its route: each REPLY to it reaches iow.reply with that route. */
uint64_t iow_submit_request(struct iow_app *app,
                            const struct vsr_request *request);
/* Submits a VSR_EVENT_CLIENT_QUERY for `client`; returns its route. */
uint64_t iow_client_query(struct iow_app *app, struct vsr_id client);
/* Submits a VSR_EVENT_READ of a copy of `barrier`; returns its cookie, which
 * the READ_READY's fence names and a refusing REPLY's route is. READ_READY
 * counts in read_ready and reaches iow.read_ready. */
uint64_t iow_read_barrier(struct iow_app *app,
                          const struct vsr_read_barrier *barrier);
/* iow_read_barrier with no deadline, for `min_op` and `consistency` (enum
 * vsr_read_consistency). */
uint64_t iow_read(struct iow_app *app, uint64_t min_op, uint32_t consistency);
void iow_make_request(struct iow_app *app, uint64_t client, uint64_t number,
                      struct vsr_io_event *out);
/* A RECONFIGURE of client `client`, number `number`, to a copy of `to` (at most
 * IOW_MEMBERS members), routed with the epoch before to->epoch; the caller's
 * `to` may change at once. Returns its route. */
uint64_t iow_reconfigure_to(struct iow_app *app, uint64_t client,
                            uint64_t number, const struct vsr_membership *to);
/* iow_reconfigure_to members 1..count (all FULL, f = (count - 1) / 2) in
 * `epoch`. */
uint64_t iow_reconfigure(struct iow_app *app, uint64_t client, uint64_t number,
                         uint64_t epoch, uint32_t count);
uint32_t iow_leases_out(const struct iow_app *app);
/* The lease of an event the engine did not consume is the caller's again. */
void iow_lease_forget(struct iow_app *app, uint64_t id);
/* vsr_io_submit with the purity guard armed, for tests that look at the
 * status themselves. */
int iow_submit(struct iow_node *n, const struct vsr_io_event *events,
               uint32_t count, uint32_t *consumed);
/* A directory for a store, through the node's executor (or mkdir on a
 * ring). */
void iow_make_directory(struct iow_node *n, const char *path);
/* Simulation: fsyncs the directory the store directories are in, as an
 * application must before it attaches. A world whose unsynced_keep_ppm is
 * below 1000000 needs it: a crash may lose a store's directory otherwise. */
void iow_sync_root(struct iow_node *n);
/* Simulation: unlinks a file of the node through its executor, as an operator
 * who makes room, or a disk that lost the file. No fsync covers it. */
void iow_unlink(struct iow_node *n, const char *path);
/* Simulation: a new file of these bytes in a directory, through the node's
 * executor; the bytes and the name are on media. */
void iow_make_file(struct iow_node *n, const char *directory, const char *name,
                   const void *bytes, uint32_t size);

/* The loop. iow_iterate drives one node for one iteration;
 * iow_round runs every ready node once and advances the simulation (or
 * sleeps briefly on rings); iow_run_until returns true once `until` holds,
 * false after `ns` of world time, once the simulation has nothing left to
 * run, or when a watch halted the loop (iow_watch). */
typedef bool (*iow_predicate)(void *ctx);
void iow_iterate(struct iow_node *n);
bool iow_round(void);
bool iow_run_until(iow_predicate until, void *ctx, uint64_t ns);
void iow_run_for(uint64_t ns);
uint64_t iow_now(void);

/* Groups. */
struct iow_group {
    uint32_t count;
    struct iow_app *apps[IOW_NODES];
};

/* Every attached member is NORMAL in one view and epoch (a crashed one,
 * not attached, is skipped). */
bool iow_group_normal(void *group);
struct iow_app *iow_group_primary(const struct iow_group *g);
/* Nodes [0, count) open, meshed, one replica each (NEW), NORMAL. */
struct iow_group iow_group_open(uint32_t count, struct vsr_id cluster);
/* STOP everywhere, detach, close every engine of the group. */
void iow_group_close(struct iow_group *g);
/* Submits `count` requests at the primary (clients 1..clients round
 * robin, numbers continuing each client's) and waits for their replies. */
void iow_group_commit(struct iow_group *g, uint32_t count);
/* The last request number iow_group_commit used for a client. */
uint64_t iow_last_number(uint64_t client);
/* Every attached replica of the group has applied at least `op`. */
bool iow_group_applied(const struct iow_group *g, uint64_t op);

/* Streams. iow_stream_open queues a STREAM_OPEN from n to node `peer` of
 * a PATTERN request (the returned requester record fills as it goes). */
struct iow_rstream *iow_stream_open(struct iow_node *n, uint64_t peer,
                                    uint64_t cookie,
                                    const struct iow_stream_request *request);
struct iow_rstream *iow_rstream_find(struct iow_node *n, uint64_t cookie);
struct iow_sstream *iow_sstream_find(struct iow_node *n, uint64_t handle);
struct iow_stream_request iow_pattern(uint64_t seed, uint64_t length,
                                      uint32_t piece);
uint8_t iow_pattern_byte(uint64_t seed, uint64_t offset);
void iow_release_data(struct iow_node *n);
/* The caller's pattern file (IOW_FILE_SEED) at IOW_CALLER_SLOT, for FILE
 * writes; made through the node's executor. */
void iow_caller_file(struct iow_node *n);

/* Targeted faults. */
void iow_rule(struct iow_node *n, iow_match match, void *ctx, uint32_t action,
              int32_t result, uint32_t count);
void iow_rules_clear(struct iow_node *n);
/* Refuses each of the node's engine submissions with `error` (negative)
 * until cleared with 0: a refused call first takes `take` records, rounded
 * up to a LINK chain's end, and with any of them every PROVIDE of its
 * batch (vsr-sim.h's executor contract). The node's loop offers the rest
 * again after the backoff. */
void iow_fail_submit(struct iow_node *n, int error, uint32_t take);
void iow_release_held(struct iow_node *n);
/* Holds matching completions again once a release has been reaped. */
void iow_hold(struct iow_node *n);
/* Releases what is held newest first and keeps holding new matches: a
 * completion order the executor contract allows for independent
 * records. */
void iow_release_held_reversed(struct iow_node *n);
uint32_t iow_rule_hits(const struct iow_node *n);
/* Matchers over the engine's user_data (slot kind in bits 48..55). */
uint8_t iow_slot_kind(uint64_t user_data);
bool iow_match_opcode(void *opcode, const struct vsr_io_sqe *sqe);

/* The errnos of decisions/errno-classes' shortage and environment lists,
 * written from its table, not taken from src/io/errors.h, so that the tests
 * that draw them hold the classification to it. */
struct iow_errno {
    int value; /* Positive. */
    const char *name;
};

#define IOW_SHORTAGES 7u
#define IOW_ENVIRONMENTS 21u

extern const struct iow_errno iow_shortage[IOW_SHORTAGES];
extern const struct iow_errno iow_environment[IOW_ENVIRONMENTS];
bool iow_is_shortage(int value);

/* The engine's records of the slot kinds in `kinds` whose completion
 * counts: a record with SKIP_SUCCESS completes only when it fails, so a
 * setup chain's errno lands on its last record. Each is made to fail in the
 * kernel before it runs (IOW_FAIL_CHAINED): a RECV takes no buffer, a SEND
 * moves no byte, a SOCKET makes no descriptor. Some fail only once they ran
 * (IOW_FAIL), as Linux would have them:
 *
 * - the teardown's records (slot kind SHUTDOWN: CANCEL, SHUTDOWN, CLOSE):
 *   Linux closes a descriptor whatever close returns, and a teardown whose
 *   CANCEL and SHUTDOWN both never ran leaves its link closing for good
 *   (open/link-teardown-refused);
 * - an ACCEPT's ECONNABORTED: it says that a connection left the backlog,
 *   and is re-armed at once (io/link.md), so it fails a real accept.
 *
 * A RECV's ENOBUFS says that the provided-buffer ring is empty: the link
 * waits for the pool, and re-arms at once when the pool holds buffers, so
 * the hook can't give it without a ring that is empty. RECVs are left out
 * of that errno's rules. */
#define IOW_KIND(k) (1u << (k))
/* The link module's records, the listeners' and the slot clears'. The
 * store's and the snapshot module's keep their own classes, and PROVIDE
 * stays fatal. */
#define IOW_LINK_KINDS                                                         \
    (IOW_KIND(VSR_IO_SLOT_LISTEN) | IOW_KIND(VSR_IO_SLOT_CONNECT) |            \
     IOW_KIND(VSR_IO_SLOT_RECV) | IOW_KIND(VSR_IO_SLOT_SEND) |                 \
     IOW_KIND(VSR_IO_SLOT_SHUTDOWN) | IOW_KIND(VSR_IO_SLOT_FILES))

struct iow_kinds {
    uint32_t kinds; /* IOW_KIND bits; the test may change them while its
                       rules stand. */
    int error;      /* Positive. */
    uint64_t hits[VSR_IO_SLOT_KINDS]; /* Records the rules marked. */
    uint64_t accepts;                 /* ACCEPTs among them. */
};

/* Two rules on n, over k (which must outlive them): one fails the matched
 * records in the kernel, the other once they ran, as above, each with
 * -error for `count` records. k counts what they mark. */
void iow_fail_kinds(struct iow_node *n, struct iow_kinds *k, uint32_t kinds,
                    int error, uint32_t count);

/* Oracles: the digest history of every cluster, the exactly-once reply
 * table and the held images are checked as ops arrive; these check the
 * rest. */
/* The digest a cluster's history holds at `op`; false when no replica
 * reached it. */
bool iow_history_at(struct vsr_id cluster, uint64_t op, uint64_t *digest);
/* For a group whose cluster is the world's only one: every request that was
 * answered as executed is in the history at the op its answer named, and no
 * request is there twice or before an earlier one of its client; every attached
 * member has applied them all, and its state is the history's. */
void iow_check_answers(const struct iow_group *g);
void iow_check_idle_replica(const struct iow_app *app);
void iow_dump_node(const struct iow_node *n);

#endif /* VSR_TEST_IO_WORLD_H */
