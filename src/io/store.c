/* The GNU declarations (O_DIRECT, AT_FDCWD) precede every system header. */
#define _GNU_SOURCE
#include "config.h"

#include "io/store.h"

#include "checked.h"
#include "io/engine.h"
#include "io/errors.h"
#include "shapes.h"
#include "validate.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

/*
 * Store: the tail ring, the write pipeline and the file life cycle
 * (docs/design/io/store.md; the format and recovery are
 * docs/design/io/store-format.md's). The file holds, in order:
 *   - layout and checks, the completion ring, the tail ring and its
 *     extents, segments and the superblock's contents;
 *   - the indexes (client table, op ring, versions, trim history) and
 *     their application;
 *   - packing, SYNC and flushes, the write pipeline;
 *   - hot and cold LOADs;
 *   - the listing of the directory and the setting aside of a damaged log
 *     (store-open.md);
 *   - recovery of an existing log (decisions/recovery-successor-rule and
 *     decisions/durable-floor): the "Recovery" section;
 *   - open, poll, prepare (creation, growth, superblock writes, flushes)
 *     and complete, status and close;
 *   - RECLAIM and freeing, admission, capture and base support.
 *
 * Bookkeeping region, in offset order (vsr_io_store_size): the segment
 * table [max_segments], the extent FIFO, the write ring [inflight_writes],
 * the op ring and the versions table [max_entries], the client table, the
 * held STORE, SYNC and LOAD queues [operations], the completion ring
 * [3 * operations], the logical state copies and the four paths. The tail
 * region is the ring [cache_bytes] followed by the two superblock blocks.
 *
 * Ring invariants (store.md, "The tail ring"): head is the unwrapped offset of
 * the next packed byte and file_head its file offset; every extent maps a ring
 * range to a file range with block boundaries coinciding, so a write of
 * [begin, end) inside one extent goes from ring + begin % size to the file at
 * extent.file_offset + (begin - extent.ring_offset); issued <= head, and every
 * byte below issued belongs to a planned write or to a ring gap skipped at a
 * wrap; writes complete out of order but `written` advances over the
 * contiguous prefix in issue order.
 */

#define NONE VSR_IO_INDEX_NONE
#define NO_SEQUENCE UINT64_C(0)
/* A path buffer: PATH_MAX on every supported platform. */
#define STORE_PATH_BYTES 4096u
#define STORE_LOG_NAME "log"
/* The log's name until it is whole (decisions/log-created-aside). */
#define STORE_TMP_NAME "log" VSR_IO_TMP_SUFFIX
#define STORE_FILE_MODE 0644u
#define STORE_SUPERBLOCKS 2u
/* Records without entries or results that the log keeps room for
 * (decisions/log-room). */
#define STORE_RESERVE_RECORDS 16u
/* Histories of at most max_clients clients each that the client table holds at
 * a time: the replica's own, and the one that replaces it. */
#define STORE_CLIENT_HISTORIES 2u
/* flush_interval_ns when the option is zero (decisions/durable-floor). */
#define STORE_FLUSH_INTERVAL_NS UINT64_C(100000000)
/* The largest single write the pipeline plans: below the kernel's per-call
 * cap, so a write is never short by design (decisions/no-split-writes). */
#define STORE_WRITE_MAX_BYTES (UINT64_C(1) << 30)
#define STORE_BLOCK_MIN 512u
/* What an open reads to find the superblocks of any block size it was not
 * given, unless two blocks are more (store-open.md, "Refusals"). */
#define STORE_PROBE_BYTES (UINT64_C(128) << 10)
/* Bytes of a GETDENTS, or the ring when it is smaller: it holds two headers
 * and two records, more than the 4096 that a useful listing takes. */
#define STORE_LISTING_BYTES (UINT64_C(32) << 10)
/* The delays before a failed operation is made again
 * (decisions/an-open-waits-for-resources, decisions/store-waits-for-disk). */
#define STORE_WAIT_MIN_NS UINT64_C(10000000)
#define STORE_WAIT_MAX_NS UINT64_C(1000000000)

/* Invariant checks in debug builds; a violation traps (see pool.c). */
#ifdef NDEBUG
#define STORE_ASSERT(condition) ((void)sizeof(condition))
#else
#define STORE_ASSERT(condition) ((condition) ? (void)0 : __builtin_trap())
#endif

enum write_state { WRITE_FREE, WRITE_PENDING, WRITE_INFLIGHT, WRITE_COMPLETE };

/* FILE slot sub-operations, in `file_op` while one is in flight. */
enum file_op {
    FILE_NONE,
    FILE_DIR,      /* OPENAT of the directory. */
    FILE_PROBE,    /* OPENAT of an existing log. */
    FILE_CREATE,   /* OPENAT of log.tmp with O_CREAT | O_TRUNC. */
    FILE_ALLOCATE, /* Creation FALLOCATE, one slot at a time. */
    FILE_FLUSH,    /* Creation FSYNC of the whole file. */
    FILE_RENAME,   /* Creation RENAMEAT of log.tmp to log. */
    FILE_DIR_SYNC, /* FSYNC of the directory: the last record of an open, or
                      of setting a log aside. */
    FILE_LIST,     /* GETDENTS of the directory. */
    FILE_CLOSE,    /* CLOSE of a damaged log. */
    FILE_ASIDE,    /* RENAMEAT of a file set aside. */
    FILE_UNLINK,   /* UNLINKAT of a stray clients file. */
    FILE_GROW,     /* Growth FALLOCATE of one more slot. */
    FILE_STAT      /* Recovery STATX of the log for its size. */
};

/* What a creation does before its OPENAT and once the first header is
 * written; in between the state names the step (prepare_create). */
enum creation_stage {
    CREATION_LIST,  /* GETDENTS, when it starts over: who makes room removes
                       files set aside. */
    CREATION_WRITE, /* OPENAT, FALLOCATEs, superblocks, header. */
    CREATION_FLUSH,
    CREATION_RENAME,
    CREATION_DIR_SYNC
};

/* Setting a log aside (store-open.md), in order: nothing is written before the
 * directory's FSYNC. */
enum aside_stage {
    ASIDE_LIST,    /* GETDENTS: the directory's next entries. */
    ASIDE_CLIENTS, /* RENAMEAT of a clients file, then the listing goes on. */
    ASIDE_CLOSE,   /* CLOSE of the log, when there is one. */
    ASIDE_LOG,     /* RENAMEAT of the log. */
    ASIDE_DIR_SYNC
};

/* Recovery (store-format.md, "Recovery"), in order; prepare_recovery advances
 * through the stages that need no I/O and issues one record for the others. */
enum recovery_stage {
    RECOVERY_NONE,
    RECOVERY_STAT,        /* STATX of the log: its size. */
    RECOVERY_SUPERBLOCKS, /* READ of the file's start: the superblocks. */
    RECOVERY_HEADERS,     /* READ of the header of slot `slot`. */
    RECOVERY_SCAN,        /* READ of the chunk at `offset`, then replay. */
    RECOVERY_IMAGE,       /* The application's image of the anchor. */
    RECOVERY_BASE,        /* The anchor's clients file (snapshot module). */
    RECOVERY_USED,        /* GETDENTS under NEW and JOIN, over an empty log or
                             none: an earlier store's files refuse them. */
    RECOVERY_FLUSH,       /* FDATASYNC: the records read are on media. */
    RECOVERY_SUPERBLOCK,  /* The superblock with run + 1 and the floor. */
    RECOVERY_FLUSH_AGAIN, /* FDATASYNC: the new run is on media. */
    RECOVERY_STRAYS,      /* GETDENTS under RECOVER: the clients files that the
                             anchor doesn't name... */
    RECOVERY_UNLINK,      /* ...and the UNLINKAT of one. */
    RECOVERY_DIR_SYNC     /* FSYNC of the directory: the log's name is. Its
                             completion ends the recovery. */
};

/* The delay before a failed operation is made again (struct
 * vsr_io_store_delay). */
enum wait_state {
    WAIT_NONE,
    WAIT_ASKED, /* The next poll starts the delay: it has the clock. */
    WAIT_ARMED  /* Until its deadline. */
};

/* What became of an operation of a READY store that is made until it
 * succeeds (store.md, "Failed operations of a running store"). */
enum store_try {
    TRY_OK,     /* It didn't fail, or succeeded since. */
    TRY_FAILED, /* It failed: it waits for its next try, or that one is out. */
    TRY_LAST    /* The same, the try being the one a stopping replica makes. */
};

/* The INSTALL of the recovered anchor (vsr_io_store_image_wanted). */
enum image_state {
    IMAGE_NONE,
    IMAGE_WANTED,  /* image_wanted reports it; the engine forwards it. */
    IMAGE_OUT,     /* The application has it. */
    IMAGE_ANSWERED /* image_status waits for the core's INSTALL. */
};

/* Scan modes: the chain is replayed until a range is judged bad twice;
 * the rest of that slot, and once the chain is over every slot it did
 * not visit, is swept for floors only: every CRC-valid record of the
 * generation, wherever it lies (a torn tail, a stale segment, a freed
 * slot), carries a sequence that was on media (decisions/durable-floor). */
enum recovery_mode {
    SCAN_CHAIN, /* Replaying; a judged range switches to SWEEP. */
    SCAN_SWEEP, /* Floors only, to the slot's end, then the successor. */
    SCAN_REST   /* Floors only over the unvisited slots, then the end. */
};

/* The `sub` of a LOAD slot taken by recovery rather than by a cold LOAD. */
#define RECOVERY_SUB 1u

enum growth_stage {
    GROWTH_NONE,
    GROWTH_ALLOCATING, /* FALLOCATE due, in flight, or failed and waiting. */
    GROWTH_SUPERBLOCK  /* The superblock naming the new slot in flight. */
};

enum flush_state {
    FLUSH_NONE,
    FLUSH_DUE,   /* Issue once written >= flush_target. */
    FLUSH_WANTED /* A SYNC asked; poll applies sync_delay_ns. */
};

enum freeing_flush {
    FREEING_FLUSH_NONE,
    FREEING_FLUSH_WANTED,  /* FLUSHING slots wait for a flush issued
                              after the superblock write completed. */
    FREEING_FLUSH_INFLIGHT /* One such flush is out. */
};

enum load_state {
    LOAD_QUEUED,  /* Records resolved; hot ones wait for a lease and a slab. */
    LOAD_READING, /* The cold read is in flight. */
    LOAD_READ     /* Read complete; waiting for a lease. */
};

/* The base file load a held RESTORE or PUBLISH waits for
 * (decisions/joint-snapshot-ops). */
enum base_state {
    BASE_NONE,
    BASE_WANTED,  /* base_wanted reports it; the snapshot module starts. */
    BASE_LOADING, /* base_begin was called. */
    BASE_LOADED   /* base_end was called; base_resume packs or fails. */
};

enum base_kind {
    BASE_PUBLISH,
    BASE_RESTORE,
    BASE_RECOVERY /* The anchor's file after the scan (store-format.md,
                     "Recovery"). */
};

/* -------------------------------------------------------------------------
 * Layout
 * ---------------------------------------------------------------------- */

struct store_plan {
    uint64_t max_record_bytes;
    uint64_t header_bytes;
    uint32_t header_blocks;
    struct vsr_io_store_costs costs;
    uint32_t extents_capacity;
    uint32_t clients_capacity;
    size_t state_bytes;
    size_t segments;
    size_t extents;
    size_t writes;
    size_t ops;
    size_t versions;
    size_t clients;
    size_t stores;
    size_t syncs;
    size_t loads;
    size_t load_refs;
    size_t completions;
    size_t state;
    size_t path;
    size_t tmp_path;
    size_t aside_from;
    size_t aside_to;
    size_t total;
    size_t alignment;
    size_t tail_bytes;
    size_t tail_alignment;
};

static bool power_of_two(uint64_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

static uint64_t round_up(uint64_t value, uint64_t multiple)
{
    return (value + multiple - 1) / multiple * multiple;
}

static bool place(size_t *offset, size_t bytes, size_t alignment, size_t *out)
{
    size_t aligned;

    if (!vsr_size_add(*offset, alignment - 1, &aligned)) {
        return false;
    }
    aligned &= ~(alignment - 1);
    *out = aligned;
    return vsr_size_add(aligned, bytes, offset);
}

static uint64_t earlier(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

static bool add64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b) {
        return false;
    }
    *out = a + b;
    return true;
}

static bool to_size(uint64_t value, size_t *out)
{
    if ((uint64_t)(size_t)value != value) {
        return false;
    }
    *out = (size_t)value;
    return true;
}

/* What the log pays for its records, each a whole number of blocks: a write
 * pads its last one, and so does the ring's end (decisions/log-room). False on
 * overflow. */
static bool store_costs(const struct vsr_io_store_options *options,
                        const struct vsr_limits *limits,
                        const struct store_plan *plan,
                        struct vsr_io_store_costs *costs)
{
    struct vsr_io_codec_record_costs bytes;
    const uint64_t block = options->block_bytes;
    uint64_t lost;

    if (vsr_io_codec_record_costs(limits, &bytes) != VSR_OK ||
        bytes.entry > UINT32_MAX || bytes.result > UINT32_MAX ||
        limits->manifest_bytes > UINT32_MAX) {
        return false;
    }
    costs->record = round_up(bytes.fixed, block);
    costs->apply = costs->record + round_up(bytes.result, block);
    /* An entry's own record, and the one that stores it again
     * (decisions/uncommitted-tail-moves). */
    costs->copy = round_up(bytes.entry, block);
    costs->entry = 2 * costs->copy + costs->apply;
    costs->reserve = STORE_RESERVE_RECORDS * costs->record +
                     2 * round_up(limits->manifest_bytes, block);
    /* A slot is sealed when the next record may not fit, so it always takes all
     * but the largest one and the padding before it. */
    lost = plan->header_bytes + plan->max_record_bytes + block;
    costs->usable =
        options->segment_bytes > lost ? options->segment_bytes - lost : 0;
    return true;
}

/* The values every layout derives from the options and the limits: the
 * record limit, the header size and what records cost. EINVAL for malformed
 * geometry, ELIMIT when the codec limits overflow. */
static int store_derive(const struct vsr_io_store_options *options,
                        const struct vsr_limits *limits,
                        struct store_plan *plan)
{
    size_t segment_limit;
    uint64_t header_bytes;

    memset(plan, 0, sizeof(*plan));
    if (!power_of_two(options->block_bytes) ||
        options->block_bytes < STORE_BLOCK_MIN || options->segment_bytes == 0 ||
        options->segment_bytes % options->block_bytes != 0 ||
        options->cache_bytes == 0 ||
        options->cache_bytes % options->block_bytes != 0) {
        return VSR_EINVAL;
    }
    if (vsr_io_codec_record_limit(limits, &plan->max_record_bytes) != VSR_OK ||
        vsr_io_codec_segment_limit(limits, &segment_limit) != VSR_OK) {
        return VSR_ELIMIT;
    }
    if (!add64(segment_limit, options->block_bytes - 1u, &header_bytes)) {
        return VSR_ELIMIT;
    }
    header_bytes -= header_bytes % options->block_bytes;
    if (header_bytes / options->block_bytes > UINT32_MAX) {
        return VSR_ELIMIT;
    }
    plan->header_bytes = header_bytes;
    plan->header_blocks = (uint32_t)(header_bytes / options->block_bytes);
    if (!store_costs(options, limits, plan, &plan->costs)) {
        return VSR_ELIMIT;
    }
    return VSR_OK;
}

/* Bytes of the logical state copies: the hard state's epoch, as an epoch
 * record with two memberships of VSR_MAX_MEMBERS, then the anchor as a
 * checkpoint record (the checkpoint, its epoch and room for VSR_MAX_SPANS
 * spans) and the manifest bytes copied out of the log record. The anchor's
 * decode takes the checkpoint, its epoch and one span, and decode_anchor puts
 * the bytes and a second span after them; the record's spans cover both spans
 * and the padding before the second. */
static bool state_bytes(const struct vsr_limits *limits, size_t *bytes)
{
    size_t manifest;
    size_t total;

    if (!vsr_size_add(sizeof(struct vsr_shape_epoch),
                      sizeof(struct vsr_shape_checkpoint), &total) ||
        !to_size(limits->manifest_bytes, &manifest) ||
        !vsr_size_add(total, manifest, &total)) {
        return false;
    }
    *bytes = total;
    return true;
}

static int store_plan(const struct vsr_io_store_options *options,
                      const struct vsr_limits *limits, struct store_plan *plan)
{
    size_t offset = 0;
    size_t bytes;
    size_t queue;
    size_t completions;
    uint64_t extents;
    uint64_t clients;
    uint64_t tail;
    int rc;

    rc = store_derive(options, limits, plan);
    if (rc != VSR_OK) {
        return rc;
    }
    /* Extents: one per segment start in the ring (a segment is sealed only
     * once fewer than a record's bytes remain) plus the wrap and the
     * partial first one. */
    if (options->segment_bytes <= plan->max_record_bytes) {
        return VSR_ELIMIT;
    }
    extents = options->cache_bytes /
                  (options->segment_bytes - plan->max_record_bytes) +
              4;
    /* A search ends at an empty entry, so the rows never fill it. */
    clients = 1;
    while (clients <= STORE_CLIENT_HISTORIES * (uint64_t)options->max_clients) {
        clients *= 2;
    }
    if (extents > UINT32_MAX || clients > UINT32_MAX ||
        !state_bytes(limits, &plan->state_bytes) ||
        !add64(options->cache_bytes,
               STORE_SUPERBLOCKS * (uint64_t)options->block_bytes, &tail) ||
        !to_size(tail, &plan->tail_bytes)) {
        return VSR_ELIMIT;
    }
    plan->extents_capacity = (uint32_t)extents;
    plan->clients_capacity = (uint32_t)clients;
    plan->tail_alignment =
        options->block_bytes > 4096u ? options->block_bytes : 4096u;
    plan->alignment = alignof(struct vsr_io_segment);
    if (!vsr_size_mul(options->max_segments, sizeof(struct vsr_io_segment),
                      &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_segment),
               &plan->segments) ||
        !vsr_size_mul(plan->extents_capacity, sizeof(struct vsr_io_extent),
                      &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_extent), &plan->extents) ||
        !vsr_size_mul(options->inflight_writes, sizeof(struct vsr_io_write),
                      &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_write), &plan->writes) ||
        !vsr_size_mul(options->max_entries, sizeof(struct vsr_io_op_ref),
                      &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_op_ref), &plan->ops) ||
        !vsr_size_mul(options->max_entries, sizeof(struct vsr_io_version),
                      &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_version),
               &plan->versions) ||
        !vsr_size_mul(plan->clients_capacity, sizeof(struct vsr_io_client),
                      &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_client), &plan->clients) ||
        !vsr_size_mul(limits->operations, sizeof(struct vsr_io_pending_store),
                      &queue) ||
        !place(&offset, queue, alignof(struct vsr_io_pending_store),
               &plan->stores) ||
        !vsr_size_mul(limits->operations, sizeof(struct vsr_io_pending_sync),
                      &queue) ||
        !place(&offset, queue, alignof(struct vsr_io_pending_sync),
               &plan->syncs) ||
        !vsr_size_mul(limits->operations, sizeof(struct vsr_io_pending_load),
                      &queue) ||
        !place(&offset, queue, alignof(struct vsr_io_pending_load),
               &plan->loads) ||
        !vsr_size_mul(limits->operations, limits->batch_entries, &queue) ||
        !vsr_size_mul(queue, sizeof(struct vsr_io_load_ref), &queue) ||
        !place(&offset, queue, alignof(struct vsr_io_load_ref),
               &plan->load_refs) ||
        !vsr_size_mul(limits->operations, 3, &completions) ||
        !vsr_size_mul(completions, sizeof(struct vsr_io_completion), &bytes) ||
        !place(&offset, bytes, alignof(struct vsr_io_completion),
               &plan->completions) ||
        !place(&offset, plan->state_bytes, alignof(struct vsr_checkpoint),
               &plan->state) ||
        !place(&offset, STORE_PATH_BYTES, 1, &plan->path) ||
        !place(&offset, STORE_PATH_BYTES, 1, &plan->tmp_path) ||
        !place(&offset, STORE_PATH_BYTES, 1, &plan->aside_from) ||
        !place(&offset, STORE_PATH_BYTES, 1, &plan->aside_to)) {
        return VSR_ELIMIT;
    }
    plan->total = offset;
    return VSR_OK;
}

int vsr_io_store_check(const struct vsr_io_store_options *options,
                       const struct vsr_limits *limits, uint32_t slab_bytes)
{
    struct store_plan plan;
    uint64_t minimum;
    uint64_t largest_write;
    int rc;

    if (options == NULL || limits == NULL) {
        return VSR_EINVAL;
    }
    if (options->segments == 0 || options->max_segments == 0 ||
        options->max_entries == 0 || options->max_clients == 0 ||
        options->inflight_writes == 0 || options->direct_io > 1 ||
        options->sync_mode > VSR_IO_SYNC_FDATASYNC ||
        options->sync_delay_ns >= VSR_NO_DEADLINE ||
        options->flush_interval_ns >= VSR_NO_DEADLINE) {
        return VSR_EINVAL;
    }
    for (size_t i = 0; i < sizeof(options->reserved); ++i) {
        if (options->reserved[i] != 0) {
            return VSR_EINVAL;
        }
    }
    rc = store_derive(options, limits, &plan);
    if (rc != VSR_OK) {
        return rc;
    }
    if (options->segments < 2 || options->max_segments < options->segments ||
        options->max_entries < limits->batch_entries) {
        return VSR_ELIMIT;
    }
    /* A record fits one slab with two blocks of alignment and one
     * segment after its header (decisions/max-record-bytes). */
    if ((uint64_t)slab_bytes < 2 * (uint64_t)options->block_bytes ||
        plan.max_record_bytes >
            (uint64_t)slab_bytes - 2 * (uint64_t)options->block_bytes ||
        options->segment_bytes < plan.header_bytes ||
        plan.max_record_bytes > options->segment_bytes - plan.header_bytes) {
        return VSR_ELIMIT;
    }
    /* Executor lengths are 32-bit: the creation FALLOCATE covers the
     * superblocks and one slot. The largest record write covers the
     * write-behind allowance, one record and its padding, and stays within
     * 1 GiB, below the kernel's per-call cap (decisions/no-split-writes). */
    if (!add64(options->segment_bytes, 2 * (uint64_t)options->block_bytes,
               &minimum) ||
        minimum > UINT32_MAX ||
        !add64(options->write_behind_bytes, plan.max_record_bytes,
               &largest_write) ||
        !add64(largest_write, options->block_bytes, &largest_write) ||
        largest_write > STORE_WRITE_MAX_BYTES) {
        return VSR_ELIMIT;
    }
    /* The ring holds the write-behind allowance, two records and the
     * seal's header with its alignment (decisions/tail-ring). */
    if (!add64(options->write_behind_bytes, 2 * plan.max_record_bytes,
               &minimum) ||
        !add64(minimum, 2 * plan.header_bytes, &minimum) ||
        !add64(minimum, options->block_bytes, &minimum) ||
        options->cache_bytes < minimum) {
        return VSR_ELIMIT;
    }
    /* After a checkpoint of everything, all slots but the current one are free:
     * they take an entry and what is kept back (decisions/log-room). */
    minimum = plan.costs.reserve + plan.costs.entry;
    if (plan.costs.usable <
        (minimum + options->segments - 2) / (options->segments - 1)) {
        return VSR_ELIMIT;
    }
    return VSR_OK;
}

int vsr_io_store_size(const struct vsr_io_store_options *options,
                      const struct vsr_limits *limits, size_t *metadata_bytes,
                      size_t *metadata_alignment, size_t *tail_bytes,
                      size_t *tail_alignment)
{
    struct store_plan plan;
    int rc;

    if (options == NULL || limits == NULL || metadata_bytes == NULL ||
        metadata_alignment == NULL || tail_bytes == NULL ||
        tail_alignment == NULL) {
        return VSR_EINVAL;
    }
    rc = store_plan(options, limits, &plan);
    if (rc != VSR_OK) {
        return rc;
    }
    *metadata_bytes = plan.total;
    *metadata_alignment = plan.alignment;
    *tail_bytes = plan.tail_bytes;
    *tail_alignment = plan.tail_alignment;
    return VSR_OK;
}

/* Builds "<path>/<name><suffix>" into the path buffer; NULL when it does not
 * fit. */
static char *file_path(char *buffer, const char *path, const char *name,
                       const char *suffix)
{
    size_t length = path != NULL ? strlen(path) : 0;
    size_t name_bytes = strlen(name);
    size_t suffix_bytes = strlen(suffix) + 1;
    size_t at = 0;

    if (length + 1 + name_bytes + suffix_bytes > STORE_PATH_BYTES) {
        return NULL;
    }
    if (length > 0) {
        memcpy(buffer, path, length + 1);
        at = length;
        if (buffer[at - 1] != '/') {
            buffer[at++] = '/';
        }
    }
    memcpy(buffer + at, name, name_bytes);
    memcpy(buffer + at + name_bytes, suffix, suffix_bytes);
    return buffer;
}

void vsr_io_store_init(struct vsr_io_store *store, void *metadata,
                       size_t metadata_size, void *tail, size_t tail_size,
                       const struct vsr_io_store_options *options,
                       const struct vsr_limits *limits, uint32_t region_index,
                       const char *path, int dir_fd)
{
    struct store_plan plan;
    unsigned char *base = metadata;
    int rc = store_plan(options, limits, &plan);

    STORE_ASSERT(rc == VSR_OK && plan.total <= metadata_size &&
                 plan.tail_bytes <= tail_size);
    (void)rc;
    (void)metadata_size;
    (void)tail_size;
    memset(store, 0, sizeof(*store));
    memset(base, 0, plan.total);
    /* The store is only ever a member of a replica (engine attach, and
     * the unit tests' replicas): the back-pointer is computed once. */
    store->replica =
        (struct vsr_io_replica *)(void *)((unsigned char *)store -
                                          offsetof(struct vsr_io_replica,
                                                   store));
    store->options = *options;
    store->limits = *limits;
    store->state = VSR_IO_STORE_CLOSED;
    store->log_slot = -1;
    store->dir_slot = NONE;
    store->dir_fd = dir_fd;
    store->path = path;
    store->header_blocks = plan.header_blocks;
    store->header_bytes = plan.header_bytes;
    store->max_record_bytes = plan.max_record_bytes;
    store->data_bytes = options->segment_bytes - plan.header_bytes;
    store->costs = plan.costs;
    store->state_region = base + plan.state;
    store->capture_floor = UINT64_MAX;
    store->segments = (struct vsr_io_segment *)(void *)(base + plan.segments);
    store->current = NONE;
    store->next_segment = 1;
    store->ring = tail;
    store->ring_size = options->cache_bytes;
    store->superblocks = store->ring + options->cache_bytes;
    store->region_index = region_index;
    store->extents = (struct vsr_io_extent *)(void *)(base + plan.extents);
    store->extents_capacity = plan.extents_capacity;
    store->writes = (struct vsr_io_write *)(void *)(base + plan.writes);
    for (uint32_t i = 0; i < options->inflight_writes; ++i) {
        store->writes[i].slot = NONE;
        store->writes[i].state = WRITE_FREE;
    }
    store->flush_slot = NONE;
    store->flush_deadline = VSR_NO_DEADLINE;
    store->idle_deadline = VSR_NO_DEADLINE;
    for (uint32_t i = 0; i < VSR_IO_STORE_WAITS; ++i) {
        store->waits[i].deadline = VSR_NO_DEADLINE;
    }
    store->ops = (struct vsr_io_op_ref *)(void *)(base + plan.ops);
    store->versions = (struct vsr_io_version *)(void *)(base + plan.versions);
    store->clients_capacity = plan.clients_capacity;
    store->clients = (struct vsr_io_client *)(void *)(base + plan.clients);
    store->stores = (struct vsr_io_pending_store *)(void *)(base + plan.stores);
    store->syncs = (struct vsr_io_pending_sync *)(void *)(base + plan.syncs);
    store->loads = (struct vsr_io_pending_load *)(void *)(base + plan.loads);
    for (uint32_t i = 0; i < limits->operations; ++i) {
        store->loads[i].refs = i;
    }
    store->load_refs =
        (struct vsr_io_load_ref *)(void *)(base + plan.load_refs);
    store->base_slot = -1;
    store->completions =
        (struct vsr_io_completion *)(void *)(base + plan.completions);
    store->file_slot = NONE;
    store->file_op = FILE_NONE;
    store->recovery.slab = NONE;
    store->recovery.io_slot = NONE;
    store->log_path =
        file_path((char *)(base + plan.path), path, STORE_LOG_NAME, "");
    store->tmp_path =
        file_path((char *)(base + plan.tmp_path), path, STORE_TMP_NAME, "");
    store->aside_from = (char *)(base + plan.aside_from);
    store->aside_to = (char *)(base + plan.aside_to);
    for (uint32_t i = 0; i < options->max_segments; ++i) {
        store->segments[i].header_write = NONE;
    }
}

/* -------------------------------------------------------------------------
 * Completions and queues
 * ---------------------------------------------------------------------- */

static uint32_t ring_slot(uint32_t head, uint32_t count, uint32_t capacity)
{
    return (uint32_t)(((uint64_t)head + count) % capacity);
}

static uint32_t completions_capacity(const struct vsr_io_store *store)
{
    return 3 * store->limits.operations;
}

/* Queues a completion for the engine; the ring holds three per outstanding
 * op, so it never fills. */
static void complete(struct vsr_io_store *store, uint64_t op, int32_t status,
                     uint32_t lease, const void *data)
{
    uint32_t capacity = completions_capacity(store);
    struct vsr_io_completion *out;

    STORE_ASSERT(store->completions_count < capacity);
    out = &store->completions[ring_slot(store->completions_head,
                                        store->completions_count, capacity)];
    store->completions_count++;
    out->op = op;
    out->status = status;
    out->lease = lease;
    out->data = data;
}

bool vsr_io_store_next_completion(struct vsr_io_store *store,
                                  struct vsr_io_completion *out)
{
    if (store == NULL || out == NULL || store->completions_count == 0) {
        return false;
    }
    *out = store->completions[store->completions_head];
    store->completions_head =
        ring_slot(store->completions_head, 1, completions_capacity(store));
    store->completions_count--;
    return true;
}

/* The replica embedding the store: LOAD results need its lease table and
 * its engine's pool. */
static struct vsr_io_replica *store_replica(struct vsr_io_store *store)
{
    return store->replica;
}

static struct vsr_io_pending_store *stores_at(struct vsr_io_store *store,
                                              uint32_t i)
{
    return &store->stores[ring_slot(store->stores_head, i,
                                    store->limits.operations)];
}

static struct vsr_io_pending_sync *syncs_at(struct vsr_io_store *store,
                                            uint32_t i)
{
    return &store->syncs[ring_slot(store->syncs_head, i,
                                   store->limits.operations)];
}

static void stores_pop(struct vsr_io_store *store)
{
    store->stores_head =
        ring_slot(store->stores_head, 1, store->limits.operations);
    store->stores_count--;
}

static void syncs_pop(struct vsr_io_store *store)
{
    store->syncs_head =
        ring_slot(store->syncs_head, 1, store->limits.operations);
    store->syncs_count--;
}

static struct vsr_io_pending_load *loads_at(struct vsr_io_store *store,
                                            uint32_t i)
{
    return &store->loads[ring_slot(store->loads_head, i,
                                   store->limits.operations)];
}

/* The record references of a queued load: its block of batch_entries. */
static struct vsr_io_load_ref *load_refs(const struct vsr_io_store *store,
                                         const struct vsr_io_pending_load *load)
{
    return &store->load_refs[(size_t)load->refs * store->limits.batch_entries];
}

static void read_settled(struct vsr_io_store *store);

/* Drops the load at position `i` of the queue, releasing the slab of a cold
 * read that is not handed to a lease. The loads behind it close up, in their
 * order, and its slot, with its block of refs, goes to the free end. The end of
 * a load whose read failed settles the reads' wait. */
static void loads_remove(struct vsr_io_store *store, uint32_t i,
                         bool release_slab)
{
    struct vsr_io_pending_load *load = loads_at(store, i);
    struct vsr_io_pending_load gone;

    if (release_slab && load->slab != NONE) {
        vsr_io_pool_release(&store_replica(store)->io->pool, load->slab);
    }
    load->slab = NONE;
    gone = *load;
    if (i == 0) {
        store->loads_head =
            ring_slot(store->loads_head, 1, store->limits.operations);
    } else {
        for (; i + 1 < store->loads_count; ++i) {
            *loads_at(store, i) = *loads_at(store, i + 1);
        }
        *loads_at(store, i) = gone;
    }
    store->loads_count--;
    if (gone.failed != 0) {
        read_settled(store);
    }
}

/* The sequence the next STORE must carry: after the newest held one. */
static uint64_t next_sequence(struct vsr_io_store *store)
{
    if (store->stores_count > 0) {
        return stores_at(store, store->stores_count - 1)->sequence + 1;
    }
    return store->readable + 1;
}

/* What the status says the store waits for: the first wait's errno. */
static void waiting_update(struct vsr_io_store *store)
{
    int32_t waiting = 0;

    for (uint32_t i = 0; i < VSR_IO_STORE_WAITS && waiting == 0; ++i) {
        waiting = store->waits[i].error;
    }
    if (store->waiting != waiting) {
        store->waiting = waiting;
        store->status_changed = 1;
    }
}

/* Nothing of `kind` is to be made again: all of it succeeded, or is over. */
static void wait_clear(struct vsr_io_store *store,
                       enum vsr_io_store_wait_kind kind)
{
    struct vsr_io_store_delay *wait = &store->waits[kind];

    memset(wait, 0, sizeof(*wait));
    wait->deadline = VSR_NO_DEADLINE;
    waiting_update(store);
}

/* A cold read worked, or the load whose read failed is over: nothing is left
 * of one that failed. */
static void read_settled(struct vsr_io_store *store)
{
    if (store->load_failed != TRY_OK) {
        store->load_failed = TRY_OK;
        wait_clear(store, VSR_IO_STORE_WAIT_READ);
    }
}

/* An operation failed with the negative errno `result`: the next delay of
 * its kind begins, unless one runs already, after which both are made again. */
static void wait_start(struct vsr_io_store *store,
                       enum vsr_io_store_wait_kind kind, int32_t result)
{
    struct vsr_io_store_delay *wait = &store->waits[kind];
    struct vsr_io_replica *replica = store_replica(store);

    if (wait->state != WAIT_NONE) {
        return;
    }
    wait->delay_ns = wait->delay_ns == 0 ? STORE_WAIT_MIN_NS
                     : wait->delay_ns < STORE_WAIT_MAX_NS / 2
                         ? wait->delay_ns * 2
                         : STORE_WAIT_MAX_NS;
    wait->state = WAIT_ASKED;
    wait->error = -result;
    waiting_update(store);
    /* A poll starts the delay, at once: this may be a prepare or another
     * module's poll, with none of the store's to come. */
    vsr_io_deadlines_arm(&replica->io->deadlines, replica->deadline_flush,
                         replica->io->now);
}

/* Fences the store: every queued op completes with FAILED and the
 * RECOVERY load, when still open, with `status`. */
static void store_fail(struct vsr_io_store *store, int32_t status)
{
    if (store->state == VSR_IO_STORE_FAILED) {
        return;
    }
    if (store->recovery.load_op != 0) {
        complete(store, store->recovery.load_op, status, NONE, NULL);
        store->recovery.load_op = 0;
    }
    store->state = VSR_IO_STORE_FAILED;
    while (store->stores_count > 0) {
        complete(store, stores_at(store, 0)->op, VSR_IO_FAILED, NONE, NULL);
        stores_pop(store);
    }
    while (store->syncs_count > 0) {
        complete(store, syncs_at(store, 0)->op, VSR_IO_FAILED, NONE, NULL);
        syncs_pop(store);
    }
    /* Queued LOADs too; a read in flight keeps its slab (cold_slab) until
     * its completion, which load_done then releases. */
    while (store->loads_count > 0) {
        struct vsr_io_pending_load *load = loads_at(store, 0);

        complete(store, load->op, VSR_IO_FAILED, NONE, NULL);
        loads_remove(store, 0, load->state != LOAD_READING);
    }
    store->base_state = BASE_NONE;
    store->flush_pending = FLUSH_NONE;
    store->flush_deadline = VSR_NO_DEADLINE;
    store->idle_deadline = VSR_NO_DEADLINE;
    store->superblock_dirty = 0;
    for (uint32_t i = 0; i < VSR_IO_STORE_WAITS; ++i) {
        wait_clear(store, (enum vsr_io_store_wait_kind)i);
    }
}

/* -------------------------------------------------------------------------
 * Failed operations (store-open.md, "Shortages and errors"; store.md,
 * "Failed operations of a running store")
 * ---------------------------------------------------------------------- */

enum vsr_io_store_fault vsr_io_store_fault(int32_t result)
{
    /* The engine's shortage list (decisions/errno-classes). */
    if (vsr_io_errno_class(result) == VSR_IO_ERRNO_SHORTAGE) {
        return VSR_IO_STORE_FAULT_SHORTAGE;
    }
    switch (result) {
    case -ENOSPC:
    case -EDQUOT:
        return VSR_IO_STORE_FAULT_ROOM;
    case -EIO:
    case -ENODATA:
    case -EILSEQ:
    case -EBADMSG:
    case -EUCLEAN:
        return VSR_IO_STORE_FAULT_RANGE;
    default:
        return VSR_IO_STORE_FAULT_ERROR;
    }
}

void vsr_io_store_wait(struct vsr_io_store *store, int32_t result)
{
    STORE_ASSERT(result < 0 && !vsr_io_store_waiting(store));
    if (store->waits[VSR_IO_STORE_WAIT_OPEN].error == 0 ||
        store->open_records > store->wait_record) {
        store->wait_record = store->open_records;
    }
    wait_start(store, VSR_IO_STORE_WAIT_OPEN, result);
}

bool vsr_io_store_waiting(const struct vsr_io_store *store)
{
    return store->waits[VSR_IO_STORE_WAIT_OPEN].state != WAIT_NONE;
}

/* A creation that starts over makes again records that succeeded before:
 * only a success past the record that failed ends its wait. */
void vsr_io_store_resumed(struct vsr_io_store *store)
{
    store->open_records++;
    if (store->waits[VSR_IO_STORE_WAIT_OPEN].error != 0 &&
        store->open_records > store->wait_record) {
        wait_clear(store, VSR_IO_STORE_WAIT_OPEN);
    }
}

/* The operation whose tries `try` follows failed with the negative errno
 * `result`. While READY it is made again after the delay of `kind`, for as
 * long as it takes. An error that no wait ends, the last try of a stopping
 * replica, and any failure of an open that open_waits gave up fence the
 * store. */
static void try_failed(struct vsr_io_store *store,
                       enum vsr_io_store_wait_kind kind, uint32_t *try,
                       int32_t result)
{
    if (store->state == VSR_IO_STORE_FAILED) {
        return;
    }
    if (store->state != VSR_IO_STORE_READY || *try == TRY_LAST ||
        vsr_io_store_fault(result) == VSR_IO_STORE_FAULT_ERROR) {
        store->error = result;
        store_fail(store, VSR_IO_FAILED);
        return;
    }
    *try = TRY_FAILED;
    wait_start(store, kind, result);
}

/* An operation is issued: again when it failed, and for the last time when
 * the replica is stopping. */
static void try_issued(const struct vsr_io_store *store, uint32_t *try)
{
    if (*try != TRY_OK && store->replica->stopping != 0) {
        *try = TRY_LAST;
    }
}

void vsr_io_store_file_failed(struct vsr_io_store *store,
                              enum vsr_io_store_wait_kind kind, int32_t result)
{
    if (store->state != VSR_IO_STORE_FAILED &&
        vsr_io_store_fault(result) != VSR_IO_STORE_FAULT_ERROR) {
        store->waits[kind].error = -result;
        waiting_update(store);
    }
}

void vsr_io_store_file_worked(struct vsr_io_store *store,
                              enum vsr_io_store_wait_kind kind)
{
    wait_clear(store, kind);
}

/* Whether the record of an open that ended with `result` is made again:
 * the open waits then. */
static bool open_waits(struct vsr_io_store *store, int32_t result)
{
    enum vsr_io_store_fault fault;

    if (result >= 0 || store->state == VSR_IO_STORE_READY ||
        store->state == VSR_IO_STORE_FAILED) {
        return false;
    }
    fault = vsr_io_store_fault(result);
    if (fault != VSR_IO_STORE_FAULT_SHORTAGE &&
        fault != VSR_IO_STORE_FAULT_ROOM) {
        return false;
    }
    vsr_io_store_wait(store, result);
    return true;
}

static void listing_start(struct vsr_io_store *store)
{
    memset(&store->listing, 0, sizeof(store->listing));
}

/* The state of a file that is not created yet: what was packed is forgotten. */
static void creation_empty(struct vsr_io_store *store)
{
    store->file_size = 0;
    store->generation = 0;
    store->superblock_revision = 0;
    store->start_segment = 0;
    store->next_segment = 1;
    store->slots = 0;
    store->current = NONE;
    memset(&store->segments[0], 0, sizeof(store->segments[0]));
    store->segments[0].header_write = NONE;
    store->head = 0;
    store->file_head = 0;
    store->issued = 0;
    store->retained_floor = 0;
    store->extents_head = 0;
    store->extents_count = 0;
    for (uint32_t i = 0; i < store->options.inflight_writes; ++i) {
        store->writes[i].slot = NONE;
        store->writes[i].state = WRITE_FREE;
    }
    store->writes_head = 0;
    store->writes_count = 0;
}

/* The creation of a log starts, at `stage`. */
static void creation_begin(struct vsr_io_store *store,
                           enum creation_stage stage)
{
    store->state = VSR_IO_STORE_CREATING;
    store->creation = stage;
    store->open_records = 0;
}

/* A creation starts over: it lists the directory, so that the status follows
 * who makes room, and goes back to its OPENAT of log.tmp, which empties the
 * file, so that no block is written twice (decisions/blocks-never-rewritten).
 * Only the first segment's header was packed. */
static void creation_restart(struct vsr_io_store *store)
{
    STORE_ASSERT(store->state == VSR_IO_STORE_CREATING &&
                 store->file_op == FILE_NONE && store->superblock_pending == 0);
    creation_begin(store, CREATION_LIST);
    creation_empty(store);
    store->log_slot = -1;
    listing_start(store);
}

/* -------------------------------------------------------------------------
 * Ring and extents
 * ---------------------------------------------------------------------- */

static uint64_t block_bytes(const struct vsr_io_store *store)
{
    return store->options.block_bytes;
}

/* Whether a write is on media only once a flush covered it. */
static bool flushes(const struct vsr_io_store *store)
{
    return store->options.sync_mode == VSR_IO_SYNC_FDATASYNC;
}

static uint64_t slot_offset(const struct vsr_io_store *store, uint32_t slot)
{
    return STORE_SUPERBLOCKS * block_bytes(store) +
           (uint64_t)slot * store->options.segment_bytes;
}

static struct vsr_io_extent *extent_at(const struct vsr_io_store *store,
                                       uint32_t i)
{
    return &store->extents[ring_slot(store->extents_head, i,
                                     store->extents_capacity)];
}

static struct vsr_io_extent *extent_newest(const struct vsr_io_store *store)
{
    if (store->extents_count == 0) {
        return NULL;
    }
    return extent_at(store, store->extents_count - 1);
}

static void extent_begin(struct vsr_io_store *store, uint32_t segment,
                         uint32_t header)
{
    struct vsr_io_extent *extent;

    STORE_ASSERT(store->extents_count < store->extents_capacity);
    extent = extent_at(store, store->extents_count);
    store->extents_count++;
    extent->file_offset = store->file_head;
    extent->ring_offset = store->head;
    extent->length = 0;
    extent->last_sequence = NO_SEQUENCE;
    extent->segment = segment;
    extent->header = header;
}

/* The ring offset below which every write completed, in issue order. After a
 * failed flush that is what the last good one covered, until the rest is
 * written again (decisions/failed-flush-writes-again). */
static uint64_t written_floor(const struct vsr_io_store *store)
{
    if (store->rewinding != 0) {
        return store->flushed_floor;
    }
    if (store->writes_count > 0) {
        return store->writes[store->writes_head].ring_begin;
    }
    return store->issued;
}

/* The ring offset below which every byte is on media: those above are never
 * overwritten, and are read from the ring alone. */
static uint64_t media_floor(const struct vsr_io_store *store)
{
    return flushes(store) ? store->flushed_floor : written_floor(store);
}

/* Makes room for n bytes at head: the extents whose ring bytes are about
 * to be overwritten are dropped or trimmed. The hold rules keep the bytes
 * not on media above the new floor. */
static void ring_reserve(struct vsr_io_store *store, uint64_t n)
{
    uint64_t end = store->head + n;
    uint64_t floor = end > store->ring_size ? end - store->ring_size : 0;

    STORE_ASSERT(n <= store->ring_size && media_floor(store) >= floor);
    /* The newest extent is the one being filled: it stays, trimmed. */
    while (store->extents_count > 1 &&
           extent_at(store, 0)->ring_offset + extent_at(store, 0)->length <=
               floor) {
        store->extents_head =
            ring_slot(store->extents_head, 1, store->extents_capacity);
        store->extents_count--;
    }
    if (store->extents_count > 0 && extent_at(store, 0)->ring_offset < floor) {
        struct vsr_io_extent *extent = extent_at(store, 0);
        uint64_t delta = floor - extent->ring_offset;

        STORE_ASSERT(delta <= extent->length);
        extent->ring_offset += delta;
        extent->file_offset += delta;
        extent->length -= delta;
        extent->header = 0; /* It no longer begins with it. */
    }
    if (floor > store->retained_floor) {
        store->retained_floor = floor;
    }
}

/* Appends n bytes at head to the newest extent (which must exist) and
 * returns their ring address; the caller fills them. */
static unsigned char *ring_append(struct vsr_io_store *store, uint64_t n)
{
    struct vsr_io_extent *extent = extent_newest(store);
    unsigned char *at;

    STORE_ASSERT(extent != NULL &&
                 store->head % store->ring_size + n <= store->ring_size);
    ring_reserve(store, n);
    at = store->ring + store->head % store->ring_size;
    extent->length += n;
    store->head += n;
    store->file_head += n;
    if (store->current != NONE) {
        store->segments[store->current].used += n;
    }
    return at;
}

/* Pads the packed bytes to the block boundary with a PAD marker, so the
 * next write starts at the next block and no block is rewritten. */
static void ring_pad(struct vsr_io_store *store)
{
    uint64_t remainder = store->head % block_bytes(store);
    uint64_t pad;

    if (remainder == 0) {
        return;
    }
    pad = block_bytes(store) - remainder;
    STORE_ASSERT(pad >= sizeof(struct vsr_io_wire_pad) &&
                 pad % VSR_IO_WIRE_ALIGN == 0);
    vsr_io_codec_put_pad(ring_append(store, pad), (uint32_t)pad);
}

/* Moves head to the next ring start when n bytes do not fit before the
 * wrap; the current write is closed first and the skipped bytes are not
 * mirrored (the file continues at the padded position). A head exactly at
 * the ring's end needs no gap, but the bytes after it go to the ring's
 * start: they begin a new extent, since an extent's ring range, and so a
 * write planned from it, must be contiguous in memory. */
static void ring_wrap(struct vsr_io_store *store, uint64_t n)
{
    const struct vsr_io_extent *newest = extent_newest(store);
    uint64_t next;

    if (store->head % store->ring_size + n <= store->ring_size) {
        if (store->head % store->ring_size == 0 && store->current != NONE &&
            newest != NULL && newest->ring_offset < store->head) {
            extent_begin(store, store->current, 0);
        }
        return;
    }
    ring_pad(store);
    next = round_up(store->head, store->ring_size);
    if (store->issued == store->head) {
        store->issued = next; /* Nothing left to issue before the gap. */
    }
    store->head = next;
    if (store->current != NONE) {
        extent_begin(store, store->current, 0);
    }
}

/* Simulates the packing of n record bytes (with a seal first when `seal`)
 * and returns the unwrapped end of the block they are padded to, for the
 * hold rules: nothing packed or padded before the next hold check reaches
 * past it. */
static uint64_t pack_end(const struct vsr_io_store *store, bool seal,
                         uint64_t n)
{
    uint64_t size = store->ring_size;
    uint64_t pos = store->head;

    if (seal) {
        pos = round_up(pos, block_bytes(store));
        if (pos % size + store->header_bytes > size) {
            pos = round_up(pos, size);
        }
        pos += store->header_bytes;
    }
    if (pos % size + n > size) {
        pos = round_up(pos, size);
    }
    return round_up(pos + n, block_bytes(store));
}

/* The unwrapped ring offset of the file range [offset, offset + length)
 * when one live extent mirrors it. An extent of a freed slot (segment
 * NONE) is dead: the file bytes it names may be rewritten. */
static bool extent_locate(const struct vsr_io_store *store, uint64_t offset,
                          uint64_t length, uint64_t *ring)
{
    for (uint32_t i = 0; i < store->extents_count; ++i) {
        const struct vsr_io_extent *extent = extent_at(store, i);

        if (extent->segment != NONE && offset >= extent->file_offset &&
            offset - extent->file_offset <= extent->length &&
            length <= extent->length - (offset - extent->file_offset)) {
            *ring = extent->ring_offset + (offset - extent->file_offset);
            return true;
        }
    }
    return false;
}

bool vsr_io_store_hot(const struct vsr_io_store *store, uint64_t offset,
                      uint32_t length, struct vsr_io_piece *piece)
{
    uint64_t ring;

    if (store == NULL || piece == NULL ||
        !extent_locate(store, offset, length, &ring)) {
        return false;
    }
    piece->base = store->ring + ring % store->ring_size;
    piece->length = length;
    return true;
}

/* -------------------------------------------------------------------------
 * Segments
 * ---------------------------------------------------------------------- */

static uint32_t segment_free_slot(const struct vsr_io_store *store)
{
    for (uint32_t i = 0; i < store->slots; ++i) {
        if (store->segments[i].number == 0 &&
            store->segments[i].phase == VSR_IO_SEGMENT_FREE) {
            return i;
        }
    }
    return NONE;
}

static void segment_seal(struct vsr_io_store *store)
{
    struct vsr_io_segment *segment;

    if (store->current == NONE) {
        return;
    }
    segment = &store->segments[store->current];
    ring_pad(store);
    segment->phase = VSR_IO_SEGMENT_SEALED;
    segment->last_sequence = store->readable;
    store->current = NONE;
}

/* Opens `slot` as the next segment: its header, carrying the logical
 * state as of now, is packed at the next block boundary of the ring
 * (after a wrap when it does not fit) as a new extent, and the slot is
 * HEADER until the write of that header completes. */
static void segment_open(struct vsr_io_store *store, uint32_t slot)
{
    struct vsr_io_segment *segment = &store->segments[slot];
    struct vsr_io_wire_segment fixed;
    struct vsr_io_segment_state state;
    unsigned char *at;
    size_t written = 0;
    bool logical;
    int rc;

    STORE_ASSERT(store->current == NONE && segment->number == 0);
    ring_pad(store);
    ring_wrap(store, store->header_bytes);
    memset(segment, 0, sizeof(*segment));
    segment->number = store->next_segment++;
    segment->first_sequence = store->readable + 1;
    segment->last_sequence = store->readable;
    segment->phase = VSR_IO_SEGMENT_HEADER;
    segment->header_write = NONE;
    store->current = slot;
    store->file_head = slot_offset(store, slot);
    extent_begin(store, slot, 1);
    memset(&fixed, 0, sizeof(fixed));
    fixed.generation = store->generation;
    fixed.segment = segment->number;
    fixed.run = store->run;
    /* The logical state once transaction 1 set it: the identity and the
     * hard state come together (the hard state's epoch is what the header
     * encodes), the anchor once one was published. */
    logical = store->identity_set && store->hard.epoch != NULL;
    state.identity = logical ? &store->identity : NULL;
    state.hard = logical ? &store->hard : NULL;
    state.checkpoint =
        logical && (store->anchor.id.hi != 0 || store->anchor.id.lo != 0)
            ? &store->anchor
            : NULL;
    state.log_begin = store->log_begin;
    state.log_end = store->log_end;
    state.client_base = store->client_base;
    state.last_sequence = store->readable;
    state.durable_floor = store->durable;
    at = ring_append(store, store->header_bytes);
    rc = vsr_io_codec_put_segment(&fixed, &state, at,
                                  (size_t)store->header_bytes, &written);
    STORE_ASSERT(rc == VSR_OK);
    (void)rc;
    (void)written;
    if (store->start_segment == 0) {
        store->start_segment = segment->number;
        store->start_slot = slot;
    }
}

/* -------------------------------------------------------------------------
 * Superblock
 * ---------------------------------------------------------------------- */

static void superblock_fill(const struct vsr_io_store *store,
                            struct vsr_io_wire_superblock *out,
                            uint64_t revision, uint32_t slots, uint64_t floor)
{
    memset(out, 0, sizeof(*out));
    out->generation = store->generation;
    out->revision = revision;
    out->cluster_hi = store->identity.cluster.hi;
    out->cluster_lo = store->identity.cluster.lo;
    out->replica = store->identity.replica;
    out->durability = store->identity.durability;
    out->block_bytes = store->options.block_bytes;
    out->segment_bytes = store->options.segment_bytes;
    out->header_blocks = store->header_blocks;
    out->slots = slots;
    out->start_segment = store->start_segment;
    out->start_slot = store->start_slot;
    out->run = store->run;
    out->durable_floor = floor;
}

/* The first option `found` differs in from the identity the options name. */
static uint32_t identity_refusal(const struct vsr_io_store *store,
                                 const struct vsr_store_identity *found)
{
    const struct vsr_store_identity *expected = &store->expected;

    if (found->cluster.hi != expected->cluster.hi ||
        found->cluster.lo != expected->cluster.lo) {
        return VSR_IO_STORE_REFUSED_CLUSTER;
    }
    if (found->replica != expected->replica) {
        return VSR_IO_STORE_REFUSED_REPLICA;
    }
    return found->durability != expected->durability
               ? VSR_IO_STORE_REFUSED_DURABILITY
               : VSR_IO_STORE_NOT_REFUSED;
}

/* Slots the file holds, from what was allocated in it. */
static uint32_t file_slots(const struct vsr_io_store *store)
{
    uint64_t fixed = STORE_SUPERBLOCKS * block_bytes(store);

    if (store->file_size < fixed) {
        return 0;
    }
    return (uint32_t)((store->file_size - fixed) /
                      store->options.segment_bytes);
}

/* -------------------------------------------------------------------------
 * Client table
 *
 * Open addressing with linear probing over clients_capacity buckets (a
 * power of two above 2 * max_clients, the most entries it takes); a deletion
 * shifts the probe chain back, so no tombstone ever accumulates. The core
 * admits new clients up to max_clients, and whatever the log brings has a
 * place (decisions/core-admits-clients).
 * ---------------------------------------------------------------------- */

static bool id_zero(struct vsr_id id)
{
    return id.hi == 0 && id.lo == 0;
}

static bool id_equal(struct vsr_id a, struct vsr_id b)
{
    return a.hi == b.hi && a.lo == b.lo;
}

static uint32_t client_home(const struct vsr_io_store *store, struct vsr_id id)
{
    uint64_t h = id.hi * UINT64_C(0x9E3779B97F4A7C15) + id.lo;

    h ^= h >> 29;
    h *= UINT64_C(0xBF58476D1CE4E5B9);
    h ^= h >> 32;
    return (uint32_t)(h & (store->clients_capacity - 1));
}

static struct vsr_io_client *client_find(const struct vsr_io_store *store,
                                         struct vsr_id id)
{
    uint32_t mask = store->clients_capacity - 1;
    uint32_t at = client_home(store, id);

    if (id_zero(id)) {
        return NULL;
    }
    for (uint32_t n = 0; n < store->clients_capacity; ++n) {
        struct vsr_io_client *entry = &store->clients[(at + n) & mask];

        if (id_zero(entry->id)) {
            return NULL;
        }
        if (id_equal(entry->id, id)) {
            return entry;
        }
    }
    return NULL;
}

/* Inserts an empty entry for an id the table does not hold; NULL once two
 * histories of max_clients each are live, which no healthy log reaches. */
static struct vsr_io_client *client_insert(struct vsr_io_store *store,
                                           struct vsr_id id)
{
    uint32_t mask = store->clients_capacity - 1;
    uint32_t at = client_home(store, id);
    struct vsr_io_client *entry;

    if (store->clients_count >=
        STORE_CLIENT_HISTORIES * (uint64_t)store->options.max_clients) {
        return NULL;
    }
    while (!id_zero(store->clients[at].id)) {
        at = (at + 1) & mask;
    }
    entry = &store->clients[at];
    memset(entry, 0, sizeof(*entry));
    entry->id = id;
    entry->base_offset = UINT64_MAX;
    entry->capture_offset = UINT64_MAX;
    entry->next_offset = UINT64_MAX;
    store->clients_count++;
    return entry;
}

/* The entry of id, created when absent; NULL when the table is full. */
static struct vsr_io_client *client_get(struct vsr_io_store *store,
                                        struct vsr_id id)
{
    struct vsr_io_client *entry = client_find(store, id);

    return entry != NULL ? entry : client_insert(store, id);
}

static void client_delete(struct vsr_io_store *store,
                          struct vsr_io_client *entry)
{
    uint32_t mask = store->clients_capacity - 1;
    uint32_t hole = (uint32_t)(entry - store->clients);
    uint32_t at = hole;

    if (entry->current.number != 0) {
        store->clients_completed--;
    }
    for (;;) {
        struct vsr_io_client *candidate;
        uint32_t home;

        at = (at + 1) & mask;
        candidate = &store->clients[at];
        if (id_zero(candidate->id)) {
            break;
        }
        /* Movable when the hole lies on its probe path from home. */
        home = client_home(store, candidate->id);
        if (((at - home) & mask) >= ((at - hole) & mask)) {
            store->clients[hole] = *candidate;
            hole = at;
        }
    }
    memset(&store->clients[hole], 0, sizeof(store->clients[hole]));
    store->clients_count--;
}

/* True when the base file being loaded gave the entry a record that its
 * transaction has not applied yet (decisions/base-files). */
static bool client_staged(const struct vsr_io_client *entry)
{
    return entry->next_offset != UINT64_MAX;
}

static bool keep_nonempty(const struct vsr_io_client *entry)
{
    return entry->current.number != 0 || entry->retained != 0 ||
           client_staged(entry);
}

/* Deletes an entry holding nothing: no record, no retained entry, nothing
 * staged. */
static void client_prune(struct vsr_io_store *store,
                         struct vsr_io_client *entry)
{
    if (!keep_nonempty(entry)) {
        client_delete(store, entry);
    }
}

/* Deletes every entry `keep` rejects. A deletion may move a later entry
 * into the bucket examined, so the bucket is examined again. */
static void clients_sweep(struct vsr_io_store *store,
                          bool (*keep)(const struct vsr_io_client *))
{
    for (uint32_t i = 0; i < store->clients_capacity;) {
        struct vsr_io_client *entry = &store->clients[i];

        if (!id_zero(entry->id) && !keep(entry)) {
            client_delete(store, entry);
        } else {
            i++;
        }
    }
}

/* -------------------------------------------------------------------------
 * Op ring, versions and the trim history (store.md, "Indexes")
 * ---------------------------------------------------------------------- */

static struct vsr_io_op_ref *op_slot(const struct vsr_io_store *store,
                                     uint64_t op)
{
    return &store->ops[op % store->options.max_entries];
}

/* The current version of op, or NULL. */
static struct vsr_io_op_ref *op_current(const struct vsr_io_store *store,
                                        uint64_t op)
{
    struct vsr_io_op_ref *ref = op_slot(store, op);

    return op != 0 && ref->op == op ? ref : NULL;
}

/* Moves a version truncated at `truncated` to the versions table. False when
 * it is full, an invariant failure: a STORE is held until its rows fit
 * (versions_hold), and recovery starts each record with an empty table. */
static bool version_add(struct vsr_io_store *store,
                        const struct vsr_io_op_ref *ref, uint64_t truncated)
{
    struct vsr_io_version *version;

    if (store->versions_count == store->options.max_entries) {
        return false;
    }
    version = &store->versions[store->versions_count++];
    memset(version, 0, sizeof(*version));
    version->op = ref->op;
    version->appended = ref->sequence;
    version->truncated = truncated;
    version->offset = ref->offset;
    version->length = ref->length;
    version->change = ref->change;
    version->index = ref->index;
    version->client = ref->client;
    return true;
}

/* The version of op valid at `sequence`, if a truncated one is. */
static const struct vsr_io_version *version_at(const struct vsr_io_store *store,
                                               uint64_t op, uint64_t sequence)
{
    for (uint32_t i = 0; i < store->versions_count; ++i) {
        const struct vsr_io_version *version = &store->versions[i];

        if (version->op == op && version->appended <= sequence &&
            sequence < version->truncated) {
            return version;
        }
    }
    return NULL;
}

static void versions_reclaim(struct vsr_io_store *store, uint64_t oldest)
{
    for (uint32_t i = 0; i < store->versions_count;) {
        if (store->versions[i].truncated <= oldest) {
            store->versions[i] = store->versions[--store->versions_count];
        } else {
            i++;
        }
    }
}

/* Records that the transaction at `sequence` moved log_begin to `begin`.
 * A full history merges the newest event into the new one: the revisions
 * between the two then report the older begin, which retains more. */
static void trims_record(struct vsr_io_store *store, uint64_t sequence,
                         uint64_t begin)
{
    struct vsr_io_trim_event *event;

    if (store->trims_count == VSR_IO_TRIM_HISTORY) {
        event = &store->trims[ring_slot(
            store->trims_head, store->trims_count - 1, VSR_IO_TRIM_HISTORY)];
    } else {
        event = &store->trims[ring_slot(store->trims_head, store->trims_count,
                                        VSR_IO_TRIM_HISTORY)];
        store->trims_count++;
    }
    event->sequence = sequence;
    event->log_begin = begin;
}

/* Advances retained_begin to log_begin as of revision `oldest`, the
 * oldest one a LOAD may still name, and clears the ring below it. */
static void trims_reclaim(struct vsr_io_store *store, uint64_t oldest)
{
    uint64_t begin = store->retained_begin;

    while (store->trims_count > 0 &&
           store->trims[store->trims_head].sequence <= oldest) {
        begin = store->trims[store->trims_head].log_begin;
        store->trims_head =
            ring_slot(store->trims_head, 1, VSR_IO_TRIM_HISTORY);
        store->trims_count--;
    }
    for (uint64_t op = store->retained_begin; op < begin; ++op) {
        struct vsr_io_op_ref *ref = op_current(store, op);

        if (ref != NULL) {
            memset(ref, 0, sizeof(*ref));
        }
    }
    if (begin > store->retained_begin) {
        store->retained_begin = begin;
    }
}

/* Drops what only revisions below `oldest` name: the op ring's entries
 * below log_begin as of it, and the versions truncated by then. */
static void revisions_reclaim(struct vsr_io_store *store, uint64_t oldest)
{
    trims_reclaim(store, oldest);
    versions_reclaim(store, oldest);
}

/* The empty log takes its bounds from the first change that names an op
 * (the core starts at 1; a recovered log has them from the header). */
static void log_start(struct vsr_io_store *store, uint64_t op)
{
    if (store->log_begin == 0 && store->log_end == 0) {
        store->log_begin = op;
        store->log_end = op;
        store->retained_begin = op;
    }
}

/* Recomputes every client's retained entry and the previous links from
 * the log, deleting the entries left with nothing. */
static int32_t retained_rebuild(struct vsr_io_store *store)
{
    for (uint32_t i = 0; i < store->clients_capacity; ++i) {
        store->clients[i].retained = 0;
    }
    for (uint64_t op = store->log_begin; op < store->log_end; ++op) {
        struct vsr_io_op_ref *ref = op_current(store, op);
        struct vsr_io_client *entry;

        if (ref == NULL) {
            continue;
        }
        ref->previous = 0;
        if (id_zero(ref->client)) {
            continue;
        }
        entry = client_get(store, ref->client);
        if (entry == NULL) {
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_CLIENTS);
        }
        ref->previous = entry->retained;
        entry->retained = op;
    }
    clients_sweep(store, keep_nonempty);
    return VSR_IO_OK;
}

/* -------------------------------------------------------------------------
 * Logical state and the client base
 * ---------------------------------------------------------------------- */

/* Content above a configured limit: during a recovery the refusal it is,
 * whose first reason the status keeps, and later a failure, since a running
 * store takes nothing above its limits. */
int32_t vsr_io_store_refuse(struct vsr_io_store *store, uint32_t refusal)
{
    if (store->state != VSR_IO_STORE_RECOVERING) {
        return VSR_IO_FAILED;
    }
    if (store->refused == VSR_IO_STORE_NOT_REFUSED) {
        store->refused = refusal;
        store->status_changed = 1;
    }
    return VSR_IO_REFUSED;
}

/* The status of checksummed content the codec rejected with `rc`. */
static int32_t decode_failure(struct vsr_io_store *store, int rc)
{
    return rc == VSR_ELIMIT
               ? vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_LIMITS)
               : VSR_IO_CORRUPT;
}

/* Bump regions over the logical state copies: the hard state's epoch in
 * the first part, the anchor with its epoch and manifest in the rest. */
static void state_regions(struct vsr_io_store *store, struct vsr_io_bump *hard,
                          struct vsr_io_bump *anchor)
{
    const size_t epoch = sizeof(struct vsr_shape_epoch);
    size_t total = 0;
    bool sized = state_bytes(&store->limits, &total);

    STORE_ASSERT(sized);
    (void)sized;
    vsr_io_bump_init(hard, store->state_region, epoch);
    vsr_io_bump_init(anchor, store->state_region + epoch, total - epoch);
}

/* Decodes a checkpoint into the anchor's state copy, its manifest bytes
 * copied out of the record, which the ring will overwrite. */
static int32_t decode_anchor(struct vsr_io_store *store,
                             struct vsr_io_cursor *payload,
                             struct vsr_checkpoint *out)
{
    struct vsr_io_bump hard;
    struct vsr_io_bump region;
    struct vsr_checkpoint *checkpoint = NULL;
    int rc;

    state_regions(store, &hard, &region);
    rc = vsr_io_codec_get_checkpoint(payload, &store->limits, &region,
                                     &checkpoint);
    if (rc != VSR_OK) {
        return decode_failure(store, rc);
    }
    if (checkpoint->manifest.size > 0) {
        size_t size = (size_t)checkpoint->manifest.size;
        unsigned char *copy = vsr_io_bump_alloc(&region, size, 1);
        struct vsr_span *span =
            vsr_io_bump_alloc(&region, sizeof(*span), alignof(struct vsr_span));

        if (copy == NULL || span == NULL) {
            return VSR_IO_FAILED; /* Sized by state_bytes: impossible. */
        }
        memcpy(copy, checkpoint->manifest.spans[0].data, size);
        span->data = copy;
        span->size = size;
        checkpoint->manifest.spans = span;
        checkpoint->manifest.count = 1;
    }
    *out = *checkpoint;
    return VSR_IO_OK;
}

enum base_source {
    BASE_FROM_CAPTURE, /* The latest capture's offsets. */
    BASE_FROM_FILE,    /* The records staged from a file, merged. */
    BASE_FROM_RESTORE  /* The same, replacing the table. */
};

static void client_take_staged(struct vsr_io_store *store,
                               struct vsr_io_client *entry)
{
    struct vsr_io_client_version *current = &entry->current;

    if (current->number == 0) {
        store->clients_completed++;
    }
    memset(current, 0, sizeof(*current));
    current->number = entry->next_number;
    current->op = entry->next_op;
    current->offset = entry->next_offset;
}

/* Merges the staged file record: a greater number replaces the entry's
 * record. True when the file covers the entry; a record the held transaction
 * itself completed may have passed the staged one since base_record compared
 * them. */
static bool client_unstage(struct vsr_io_store *store,
                           struct vsr_io_client *entry)
{
    struct vsr_io_client_version *current = &entry->current;

    if (!client_staged(entry) || entry->next_number < current->number ||
        (entry->next_number == current->number &&
         entry->next_op != current->op)) {
        return false;
    }
    if (entry->next_number > current->number) {
        client_take_staged(store, entry);
    }
    return true;
}

/* Makes `id` the client base at `sequence`: the entries the file covers
 * point at it, and client_base is `sequence` lowered below the record of
 * any entry it does not cover, so that the floor rule client_base + 1
 * never frees a record only the log holds. */
static void base_mark(struct vsr_io_store *store, uint64_t at);

/* The base file `id` at `sequence`, applied by the transaction (or the
 * snapshot module's call) at revision `at`. What was staged is used up. */
static void base_apply(struct vsr_io_store *store, struct vsr_id id,
                       uint64_t sequence, uint64_t at, enum base_source source)
{
    uint64_t base = sequence;

    if (source == BASE_FROM_RESTORE) {
        clients_sweep(store, client_staged);
    }
    for (uint32_t i = 0; i < store->clients_capacity; ++i) {
        struct vsr_io_client *entry = &store->clients[i];

        if (id_zero(entry->id)) {
            continue;
        }
        if (source == BASE_FROM_CAPTURE) {
            entry->base_offset = entry->capture_offset;
        } else if (source == BASE_FROM_RESTORE) {
            /* These are exactly the staged records. Even an equal request
             * and op can have a different result in the new history. */
            client_take_staged(store, entry);
            entry->base_offset = entry->next_offset;
            entry->next_offset = UINT64_MAX;
        } else {
            entry->base_offset =
                client_unstage(store, entry) ? entry->next_offset : UINT64_MAX;
            entry->next_offset = UINT64_MAX;
        }
        /* A record only the file has is read where this file holds it. */
        if (entry->current.number != 0 && entry->current.sequence == 0 &&
            entry->base_offset != UINT64_MAX) {
            entry->current.offset = entry->base_offset;
        }
        if (entry->current.number != 0 && entry->base_offset == UINT64_MAX &&
            entry->current.sequence <= base) {
            base =
                entry->current.sequence > 0 ? entry->current.sequence - 1 : 0;
        }
    }
    store->client_base = base;
    store->client_base_id = id;
    base_mark(store, at);
}

/* -------------------------------------------------------------------------
 * Index application (store.md, "Indexes")
 * ---------------------------------------------------------------------- */

/* An APPEND of entries the log holds already (decisions/uncommitted-tail-moves):
 * each op's record is this one from now on, and the one before goes to the
 * versions table, as a TRUNCATE's would, for the revisions that still name it.
 * The log, its end and the clients' retained entries stay. The store checks
 * the op and the client, which it has at hand, not the bytes. In a recovery an
 * op that no record replayed so far held is filled in: its earlier records were
 * in slots freed since, and the retained entries are rebuilt at the end. */
static int32_t append_again(struct vsr_io_store *store, uint64_t sequence,
                            uint64_t op, struct vsr_id client, uint64_t offset,
                            uint32_t length, uint32_t change, uint32_t index)
{
    struct vsr_io_op_ref *ref = op_slot(store, op);
    struct vsr_io_op_ref old = *ref;

    if (ref->op == op) {
        if (!id_equal(ref->client, client)) {
            return VSR_IO_CORRUPT;
        }
        if (!version_add(store, ref, sequence)) {
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
        }
    } else if (ref->op != 0) {
        return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
    } else if (store->state != VSR_IO_STORE_RECOVERING) {
        return VSR_IO_CORRUPT;
    } else {
        memset(&old, 0, sizeof(old));
        old.client = client;
        store->recovery.refilled = 1;
    }
    memset(ref, 0, sizeof(*ref));
    ref->op = op;
    ref->sequence = sequence;
    ref->offset = offset;
    ref->length = length;
    ref->change = change;
    ref->index = index;
    ref->client = old.client;
    ref->previous = old.previous;
    if (op + 1 > store->again_end) {
        store->again_end = op + 1;
    }
    /* A REQUEST load of an older revision can't follow the previous links past
     * a record that is newer than the entry. */
    store->reindexed = sequence;
    return VSR_IO_OK;
}

static int32_t apply_append(struct vsr_io_store *store, uint64_t sequence,
                            uint64_t offset, uint32_t length, uint32_t index,
                            const struct vsr_io_wire_change *change,
                            struct vsr_io_cursor *payload)
{
    bool again;

    if (change->count == 0 || change->first == 0) {
        return VSR_IO_CORRUPT;
    }
    log_start(store, change->first);
    /* At the log's end, or wholly inside the log: no gap, and no APPEND that
     * does both. */
    again = change->first < store->log_end;
    if (again ? change->first < store->log_begin ||
                    change->count > store->log_end - change->first
              : change->first != store->log_end) {
        return VSR_IO_CORRUPT;
    }
    for (uint32_t i = 0; i < change->count; ++i) {
        struct vsr_io_op_ref *ref;
        struct vsr_io_cursor blob;
        struct vsr_id client;
        uint64_t op;
        uint64_t epoch;
        uint64_t view;
        uint64_t number;
        uint64_t size;
        uint32_t type;
        uint32_t body;

        if (!vsr_io_cursor_u64(payload, &op) ||
            !vsr_io_cursor_u64(payload, &epoch) ||
            !vsr_io_cursor_u64(payload, &view) ||
            !vsr_io_cursor_u64(payload, &client.hi) ||
            !vsr_io_cursor_u64(payload, &client.lo) ||
            !vsr_io_cursor_u64(payload, &number) ||
            !vsr_io_cursor_u32(payload, &type) ||
            !vsr_io_cursor_u32(payload, &body) ||
            body % VSR_IO_WIRE_ALIGN != 0) {
            return VSR_IO_CORRUPT;
        }
        blob = *payload;
        if (!vsr_io_cursor_skip(payload, body) || op != change->first + i ||
            (!again && op != store->log_end)) {
            return VSR_IO_CORRUPT;
        }
        if (type == VSR_REQUEST_COMMAND) {
            if (body < sizeof(size) || !vsr_io_cursor_u64(&blob, &size)) {
                return VSR_IO_CORRUPT;
            }
            if (size > store->limits.command_bytes) {
                return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_LIMITS);
            }
        }
        if (again) {
            int32_t status = append_again(store, sequence, op, client, offset,
                                          length, index, i);

            if (status != VSR_IO_OK) {
                return status;
            }
            continue;
        }
        ref = op_slot(store, op);
        if (ref->op != 0 && ref->op != op) {
            /* An unreclaimed revision names it, or the log holds more ops
             * than the ring. */
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
        }
        memset(ref, 0, sizeof(*ref));
        ref->op = op;
        ref->sequence = sequence;
        ref->offset = offset;
        ref->length = length;
        ref->change = index;
        ref->index = i;
        ref->client = client;
        if (!id_zero(client)) {
            struct vsr_io_client *entry = client_get(store, client);

            if (entry == NULL) {
                return vsr_io_store_refuse(store,
                                           VSR_IO_STORE_REFUSED_MAX_CLIENTS);
            }
            ref->previous = entry->retained;
            entry->retained = op;
        }
        store->log_end = op + 1;
    }
    return VSR_IO_OK;
}

static int32_t apply_truncate(struct vsr_io_store *store, uint64_t sequence,
                              uint64_t first)
{
    if (first == 0 || first < store->log_begin) {
        return VSR_IO_CORRUPT;
    }
    for (uint64_t op = store->log_end; op > first; --op) {
        struct vsr_io_op_ref *ref = op_current(store, op - 1);

        if (ref == NULL) {
            continue;
        }
        if (!version_add(store, ref, sequence)) {
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
        }
        if (!id_zero(ref->client)) {
            struct vsr_io_client *entry = client_find(store, ref->client);

            if (entry != NULL && entry->retained == op - 1) {
                entry->retained =
                    ref->previous >= store->log_begin &&
                            op_current(store, ref->previous) != NULL
                        ? ref->previous
                        : 0;
                client_prune(store, entry);
            }
        }
        memset(ref, 0, sizeof(*ref));
    }
    if (first < store->log_end) {
        store->log_end = first;
    }
    store->reindexed = sequence;
    return VSR_IO_OK;
}

/* The completed clients are at most max_clients, in the core's admission, in a
 * checkpoint and in a log: more come from a replica with another limit. */
static int32_t clients_check(struct vsr_io_store *store)
{
    return store->clients_completed <= store->options.max_clients
               ? VSR_IO_OK
               : vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_CLIENTS);
}

static int32_t apply_clients(struct vsr_io_store *store, uint64_t sequence,
                             uint64_t offset, uint32_t length, uint32_t index,
                             const struct vsr_io_wire_change *change,
                             struct vsr_io_cursor *payload)
{
    if (change->count == 0) {
        return VSR_IO_CORRUPT;
    }
    for (uint32_t i = 0; i < change->count; ++i) {
        struct vsr_io_wire_client_record wire;
        struct vsr_io_client *entry;
        struct vsr_id client;

        if (vsr_io_codec_skip_client_record(payload, &wire) != VSR_OK) {
            return VSR_IO_CORRUPT;
        }
        client.hi = wire.client_hi;
        client.lo = wire.client_lo;
        if (id_zero(client) || wire.number == 0) {
            return VSR_IO_CORRUPT;
        }
        if (wire.length > store->limits.result_bytes) {
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_LIMITS);
        }
        if (wire.op > store->results_through) {
            store->results_through = wire.op;
        }
        entry = client_get(store, client);
        if (entry == NULL) {
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_CLIENTS);
        }
        if (wire.number < entry->current.number) {
            continue; /* A replayed older result never moves it back. */
        }
        if (wire.number == entry->current.number) {
            if (wire.op != entry->current.op) {
                return VSR_IO_CORRUPT;
            }
            continue;
        }
        if (entry->current.number == 0) {
            store->clients_completed++;
        }
        memset(&entry->current, 0, sizeof(entry->current));
        entry->current.number = wire.number;
        entry->current.op = wire.op;
        entry->current.sequence = sequence;
        entry->current.offset = offset;
        entry->current.length = length;
        entry->current.change = index;
        entry->current.index = i;
    }
    store->clients_sequence = sequence;
    return clients_check(store);
}

static int32_t apply_hard_state(struct vsr_io_store *store,
                                struct vsr_io_cursor *payload)
{
    struct vsr_io_bump region;
    struct vsr_io_bump anchor;
    struct vsr_hard_state hard;
    int rc;

    state_regions(store, &region, &anchor);
    rc = vsr_io_codec_get_hard_state(payload, &store->limits, &region, &hard);
    if (rc != VSR_OK) {
        return decode_failure(store, rc);
    }
    if (!vsr_hard_restart_fields_valid(&hard) ||
        hard.promised < store->hard.promised) {
        return VSR_IO_CORRUPT;
    }
    store->hard = hard;
    return VSR_IO_OK;
}

static int32_t apply_publish(struct vsr_io_store *store, uint64_t sequence,
                             struct vsr_io_cursor *payload)
{
    struct vsr_checkpoint checkpoint;
    int32_t status = decode_anchor(store, payload, &checkpoint);

    if (status != VSR_IO_OK) {
        return status;
    }
    store->anchor = checkpoint;
    if (id_equal(checkpoint.id, store->last_capture)) {
        base_apply(store, checkpoint.id, store->last_capture_sequence, sequence,
                   BASE_FROM_CAPTURE);
    } else if (store->base_state == BASE_LOADED &&
               id_equal(store->base_id, checkpoint.id)) {
        base_apply(store, checkpoint.id, sequence, sequence, BASE_FROM_FILE);
        store->base_state = BASE_NONE;
    } else if (!id_equal(checkpoint.id, store->client_base_id)) {
        /* A witness, or recovery replaying: the published snapshot is
         * the base from this sequence (recovery loads its file once the
         * scan is done and lowers the base below the records the file
         * does not cover; a witness keeps no table). */
        store->client_base = sequence;
        store->client_base_id = checkpoint.id;
        base_mark(store, sequence);
    }
    if (checkpoint.op > store->results_through) {
        store->results_through = checkpoint.op;
    }
    return clients_check(store);
}

static bool restore_rewinds(uint64_t begin, uint64_t old_begin)
{
    return begin != 0 && begin < old_begin;
}

/* The old log begins too late to continue the base. Start the ring at the
 * new beginning, keeping the old records as versions for pre-RESTORE loads.
 * This includes a prior TRIM's entries still retained for those loads;
 * its trim events no longer apply to the ring. */
static int32_t restore_rebase(struct vsr_io_store *store, uint64_t sequence,
                              uint64_t begin)
{
    for (uint32_t i = 0; i < store->options.max_entries; ++i) {
        struct vsr_io_op_ref *ref = &store->ops[i];

        if (ref->op == 0) {
            continue;
        }
        if (store->state != VSR_IO_STORE_RECOVERING &&
            !version_add(store, ref, sequence)) {
            return vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
        }
        memset(ref, 0, sizeof(*ref));
    }
    store->log_begin = begin;
    store->log_end = begin;
    store->retained_begin = begin;
    store->trims_head = 0;
    store->trims_count = 0;
    store->again_end = 0;
    return VSR_IO_OK;
}

static int32_t apply_restore(struct vsr_io_store *store, uint64_t sequence,
                             uint32_t count, struct vsr_io_cursor *payload)
{
    struct vsr_checkpoint checkpoint = {0};
    int32_t status;
    uint64_t begin;

    if (count != 0) {
        status = decode_anchor(store, payload, &checkpoint);
        if (status != VSR_IO_OK) {
            return status;
        }
    }
    if (checkpoint.op == UINT64_MAX) {
        return VSR_IO_CORRUPT;
    }
    begin = checkpoint.op + 1;
    log_start(store, begin);
    if (restore_rewinds(begin, store->log_begin)) {
        status = restore_rebase(store, sequence, begin);
        if (status != VSR_IO_OK) {
            return status;
        }
    } else if (begin > store->log_begin) {
        /* Entries through the base leave the log as by a TRIM; the ring
         * keeps them for older revisions until RECLAIM. */
        store->log_begin = begin;
        if (store->log_end < begin) {
            store->log_end = begin;
        }
        trims_record(store, sequence, begin);
    }
    store->anchor = checkpoint;
    /* Without a staged file the completed table becomes empty: there is
     * no checkpoint, this is a witness, or recovery will load the final
     * anchor's file after the scan. */
    base_apply(store, checkpoint.id, sequence, sequence, BASE_FROM_RESTORE);
    store->results_through = checkpoint.op;
    if (store->base_state == BASE_LOADED &&
        id_equal(store->base_id, checkpoint.id)) {
        store->base_state = BASE_NONE;
    }
    status = clients_check(store);
    if (status == VSR_IO_OK) {
        status = retained_rebuild(store);
    }
    store->reindexed = sequence;
    store->restored = sequence;
    return status;
}

static int32_t apply_trim(struct vsr_io_store *store, uint64_t sequence,
                          uint64_t first)
{
    if (first == 0) {
        return VSR_IO_CORRUPT;
    }
    log_start(store, first);
    if (first > store->log_end) {
        first = store->log_end;
    }
    if (first <= store->log_begin) {
        return VSR_IO_OK;
    }
    for (uint64_t op = store->log_begin; op < first; ++op) {
        const struct vsr_io_op_ref *ref = op_current(store, op);
        struct vsr_io_client *entry;

        if (ref == NULL || id_zero(ref->client)) {
            continue;
        }
        entry = client_find(store, ref->client);
        if (entry != NULL && entry->retained == op) {
            entry->retained = 0;
            client_prune(store, entry);
        }
    }
    store->log_begin = first;
    trims_record(store, sequence, first);
    store->reindexed = sequence;
    return VSR_IO_OK;
}

static int32_t apply_identity(struct vsr_io_store *store, uint64_t sequence,
                              struct vsr_io_cursor *payload)
{
    struct vsr_store_identity identity;

    if (sequence != 1 || store->identity_set ||
        vsr_io_codec_get_identity(payload, &identity) != VSR_OK) {
        return VSR_IO_CORRUPT;
    }
    if (store->state == VSR_IO_STORE_RECOVERING && store->recovery.named == 0) {
        uint32_t refusal = identity_refusal(store, &identity);

        if (refusal != VSR_IO_STORE_NOT_REFUSED) {
            return vsr_io_store_refuse(store, refusal);
        }
    }
    store->identity = identity;
    store->identity_set = true;
    store->superblock_dirty = 1; /* The superblock carries the identity. */
    return VSR_IO_OK;
}

static int32_t apply_change(struct vsr_io_store *store, uint64_t sequence,
                            uint64_t offset, uint32_t length, uint32_t index,
                            const struct vsr_io_wire_change *change,
                            struct vsr_io_cursor *payload)
{
    switch (change->type) {
    case VSR_STORE_APPEND:
        return apply_append(store, sequence, offset, length, index, change,
                            payload);
    case VSR_STORE_TRUNCATE:
        return apply_truncate(store, sequence, change->first);
    case VSR_STORE_CLIENTS:
        return apply_clients(store, sequence, offset, length, index, change,
                             payload);
    case VSR_STORE_HARD_STATE:
        return apply_hard_state(store, payload);
    case VSR_STORE_PUBLISH_CHECKPOINT:
        return apply_publish(store, sequence, payload);
    case VSR_STORE_RESTORE_CHECKPOINT:
        return apply_restore(store, sequence, change->count, payload);
    case VSR_STORE_TRIM:
        return apply_trim(store, sequence, change->first);
    case VSR_STORE_IDENTITY:
        return apply_identity(store, sequence, payload);
    default:
        return VSR_IO_CORRUPT;
    }
}

/* Reads the record header at `bytes` and its change descriptors, each
 * checked against the record's length (the codec bounds neither offset +
 * length nor the descriptors' own bytes). */
static int32_t record_changes(const unsigned char *bytes, uint32_t length,
                              struct vsr_io_wire_record *header,
                              struct vsr_io_wire_change *changes)
{
    struct vsr_io_cursor cursor;
    uint32_t kind = 0;
    uint64_t descriptors;

    vsr_io_cursor_init_one(&cursor, bytes, length);
    if (vsr_io_codec_get_record(&cursor, length, header, &kind) != VSR_OK ||
        kind != VSR_IO_SCAN_RECORD || header->length != length) {
        return VSR_IO_CORRUPT;
    }
    descriptors = sizeof(*header) +
                  (uint64_t)header->count * sizeof(struct vsr_io_wire_change);
    for (uint32_t i = 0; i < header->count; ++i) {
        if (vsr_io_codec_get_change(&cursor, &changes[i]) != VSR_OK ||
            changes[i].offset < descriptors || changes[i].offset > length ||
            changes[i].length > length - changes[i].offset) {
            return VSR_IO_CORRUPT;
        }
    }
    return VSR_IO_OK;
}

/* Applies one packed record to the indexes (store.md, "Indexes") from its
 * bytes: the ring copy of a STORE, or a recovery slab. False with the status
 * to fail with: CORRUPT for bytes the codec rejects or a change that
 * contradicts the log; for an index at capacity or content above another
 * limit, REFUSED in a recovery and FAILED for a STORE. */
static bool index_apply(struct vsr_io_store *store, uint64_t offset,
                        uint32_t length, const unsigned char *bytes,
                        int32_t *status)
{
    struct vsr_io_wire_record header;
    struct vsr_io_wire_change changes[VSR_MAX_STORE_CHANGES];
    const uint64_t committed = store->hard.committed;
    bool restoring = false;

    *status = record_changes(bytes, length, &header, changes);
    if (*status != VSR_IO_OK) {
        return false;
    }
    for (uint32_t i = 0; i < header.count; ++i) {
        if (changes[i].type == VSR_STORE_RESTORE_CHECKPOINT) {
            if (header.count != 2 ||
                changes[1u - i].type != VSR_STORE_HARD_STATE) {
                *status = VSR_IO_CORRUPT;
                return false;
            }
            restoring = true;
        }
    }
    for (uint32_t i = 0; i < header.count; ++i) {
        struct vsr_io_cursor payload;

        vsr_io_cursor_init_one(&payload, bytes + changes[i].offset,
                               changes[i].length);
        *status = apply_change(store, header.sequence, offset, length, i,
                               &changes[i], &payload);
        if (*status != VSR_IO_OK) {
            return false;
        }
    }
    if ((restoring && (store->hard.committed < store->anchor.op ||
                       store->hard.committed >= store->log_end)) ||
        (store->hard.committed < committed &&
         (!restoring || VSR_VIEW_RESTART(store->hard.view) <=
                            VSR_VIEW_RESTART(store->hard.last_normal_view)))) {
        *status = VSR_IO_CORRUPT;
        return false;
    }
    /* Check against the resulting log, after any changes to its end. */
    if (store->hard.epoch != NULL &&
        !vsr_hard_restart_report_valid(
            &store->hard, store->log_end != 0 ? store->log_end : 1)) {
        *status = VSR_IO_CORRUPT;
        return false;
    }
    return true;
}

/* A RESTORE with a checkpoint, or a PUBLISH of a snapshot other than the
 * latest capture and the current base, waits for its clients file before packing
 * (decisions/joint-snapshot-ops) when the replica's role after the transaction
 * is FULL. True while `pending` must wait; base_wanted reports the file. */
static bool base_hold(struct vsr_io_store *store,
                      const struct vsr_io_pending_store *pending)
{
    const struct vsr_store *transaction = pending->transaction;
    const struct vsr_checkpoint *wanted = NULL;
    uint32_t role = store->hard.role;
    uint32_t kind = BASE_PUBLISH;

    if (store->base_state == BASE_LOADED) {
        return false;
    }
    if (store->base_state != BASE_NONE) {
        return true;
    }
    for (uint32_t i = 0; i < transaction->count; ++i) {
        const struct vsr_change *change = &transaction->changes[i];

        if (change->type == VSR_STORE_HARD_STATE && change->data != NULL) {
            role = ((const struct vsr_hard_state *)change->data)->role;
        }
    }
    for (uint32_t i = 0; i < transaction->count; ++i) {
        const struct vsr_change *change = &transaction->changes[i];
        const struct vsr_checkpoint *checkpoint = change->data;

        if (checkpoint == NULL) {
            continue;
        }
        if (change->type == VSR_STORE_RESTORE_CHECKPOINT) {
            wanted = checkpoint;
            kind = BASE_RESTORE;
        } else if (change->type == VSR_STORE_PUBLISH_CHECKPOINT &&
                   !id_equal(checkpoint->id, store->last_capture) &&
                   !id_equal(checkpoint->id, store->client_base_id)) {
            wanted = checkpoint;
            kind = BASE_PUBLISH;
        }
    }
    if (wanted == NULL || role != VSR_MEMBER_FULL) {
        return false;
    }
    store->base_state = BASE_WANTED;
    store->base_kind = kind;
    store->base_id = wanted->id;
    store->base_sequence = pending->sequence;
    store->base_op = pending->op;
    return true;
}

/* -------------------------------------------------------------------------
 * Packing
 * ---------------------------------------------------------------------- */

static void flush_request(struct vsr_io_store *store);
static bool reclaim_pending(const struct vsr_io_store *store);
static uint64_t readers_floor(const struct vsr_io_store *store);
static bool growth_due(const struct vsr_io_store *store);

/* True while a freed slot waits for the superblock write that lets it be
 * reused. */
static bool segment_freeing(const struct vsr_io_store *store)
{
    for (uint32_t i = 0; i < store->slots; ++i) {
        if (store->segments[i].phase == VSR_IO_SEGMENT_FREEING ||
            store->segments[i].phase == VSR_IO_SEGMENT_FLUSHING) {
            return true;
        }
    }
    return false;
}

/* Whether anything under way gives a STORE the slot it needs without a later
 * STORE (decisions/freeing-floor), once free_segments freed what it could: a
 * growth, one that waits for the disk included; a freed slot that waits for
 * its superblock or flush; a floor term that waits for the media; or a slot
 * that no revision needs any more and that a capture, a queued load or its
 * own unwritten bytes still keep. Each of them ends. */
static bool slot_coming(const struct vsr_io_store *store)
{
    uint64_t floor;

    if (store->growth != GROWTH_NONE || segment_freeing(store) ||
        reclaim_pending(store)) {
        return true;
    }
    floor = readers_floor(store);
    for (uint32_t i = 0; i < store->slots; ++i) {
        if (store->segments[i].phase == VSR_IO_SEGMENT_SEALED &&
            store->segments[i].last_sequence < floor) {
            return true;
        }
    }
    return false;
}

static uint64_t restore_begin(const struct vsr_change *change)
{
    const struct vsr_checkpoint *checkpoint = change->data;

    /* An overflowing op wraps the projected begin to 0. It is CORRUPT,
     * which apply_restore tells, and waits for no version rows. */
    return checkpoint == NULL ? 1 : checkpoint->op + 1;
}

/* True while the versions table has too few rows for the STORE
 * (decisions/truncate-waits-for-versions). The ring fits once a RECLAIM
 * emptied the table; when one waits for the media, request a flush. */
static bool versions_hold(struct vsr_io_store *store,
                          const struct vsr_io_pending_store *pending)
{
    const struct vsr_store *transaction = pending->transaction;
    uint64_t end = store->log_end;
    uint64_t rows = 0;

    for (uint32_t i = 0; i < transaction->count; ++i) {
        const struct vsr_change *change = &transaction->changes[i];

        if (change->type == VSR_STORE_RESTORE_CHECKPOINT &&
            restore_rewinds(restore_begin(change), store->log_begin)) {
            for (uint32_t k = 0; k < store->options.max_entries; ++k) {
                rows += store->ops[k].op != 0 ? 1u : 0u;
            }
        }
        /* Below log_begin it is CORRUPT, which apply_truncate tells. */
        if (change->type == VSR_STORE_TRUNCATE &&
            change->first >= store->log_begin && change->first < end) {
            rows += end - change->first;
            end = change->first;
        }
        /* Entries named again keep their old records as versions. */
        if (change->type == VSR_STORE_APPEND) {
            if (change->first < end) {
                rows += change->count;
            } else if (change->first + change->count > end) {
                end = change->first + change->count;
            }
        }
    }
    if (rows <= store->options.max_entries - store->versions_count) {
        return false;
    }
    if (reclaim_pending(store) && store->written > store->flushed) {
        flush_request(store);
    }
    return true;
}

/* The log as it will be once the STOREs held so far are packed. */
struct log_ahead {
    uint64_t begin;     /* log_begin */
    uint64_t end;       /* log_end */
    uint64_t retained;  /* retained_begin */
    uint64_t results;   /* Results are stored through this op. */
    uint64_t committed; /* The commitment stored. */
    uint64_t bytes;     /* What those STOREs take. */
    uint32_t role;      /* enum vsr_member_role */
};

static void change_ahead(const struct vsr_change *change,
                         struct log_ahead *ahead)
{
    switch ((enum vsr_change_type)change->type) {
    case VSR_STORE_APPEND:
        if (ahead->begin == 0) {
            ahead->begin = change->first;
            ahead->retained = change->first;
        }
        /* One that names held entries again leaves the end where it is. */
        if (change->first + change->count > ahead->end) {
            ahead->end = change->first + change->count;
        }
        return;
    case VSR_STORE_TRUNCATE:
        if (change->first < ahead->end) {
            ahead->end = change->first;
        }
        return;
    case VSR_STORE_CLIENTS: {
        const struct vsr_client_record *records = change->data;

        for (uint32_t i = 0; i < change->count; ++i) {
            if (records[i].op > ahead->results) {
                ahead->results = records[i].op;
            }
        }
        return;
    }
    case VSR_STORE_HARD_STATE: {
        const struct vsr_hard_state *hard = change->data;

        ahead->role = hard->role;
        ahead->committed = hard->committed;
        return;
    }
    case VSR_STORE_PUBLISH_CHECKPOINT: {
        const struct vsr_checkpoint *checkpoint = change->data;

        if (checkpoint->op > ahead->results) {
            ahead->results = checkpoint->op;
        }
        return;
    }
    case VSR_STORE_RESTORE_CHECKPOINT: {
        const uint64_t begin = restore_begin(change);

        if (begin == 0) {
            return;
        }
        if (ahead->begin == 0 || restore_rewinds(begin, ahead->begin)) {
            ahead->end = begin;
            ahead->retained = begin;
        } else if (begin > ahead->end) {
            ahead->end = begin;
        }
        ahead->begin = begin;
        ahead->results = begin - 1;
        return;
    }
    case VSR_STORE_TRIM: {
        uint64_t first = change->first;

        if (ahead->begin == 0) {
            ahead->begin = first;
            ahead->end = first;
            ahead->retained = first;
        }
        if (first > ahead->end) {
            first = ahead->end;
        }
        if (first > ahead->begin) {
            ahead->begin = first;
        }
        return;
    }
    case VSR_STORE_IDENTITY:
    default:
        return;
    }
}

static struct log_ahead log_ahead(const struct vsr_io_store *store)
{
    struct log_ahead ahead = {.begin = store->log_begin,
                              .end = store->log_end,
                              .retained = store->retained_begin,
                              .results = store->results_through,
                              .committed = store->hard.committed,
                              .role = store->hard.role};

    for (uint32_t i = 0; i < store->stores_count; ++i) {
        const struct vsr_io_pending_store *pending = &store->stores[ring_slot(
            store->stores_head, i, store->limits.operations)];

        ahead.bytes += round_up(pending->bytes, block_bytes(store));
        for (uint32_t k = 0; k < pending->transaction->count; ++k) {
            change_ahead(&pending->transaction->changes[k], &ahead);
        }
    }
    return ahead;
}

/* What the log takes for sure, with no growth and no slot freed
 * (decisions/log-room): the rest of the current segment, if it still takes a
 * largest record, and every slot that is free or being freed. */
static uint64_t log_takes(const struct vsr_io_store *store)
{
    uint64_t bytes = 0;

    if (store->current != NONE) {
        uint64_t left =
            store->options.segment_bytes -
            round_up(store->segments[store->current].used, block_bytes(store));

        if (left >= store->max_record_bytes + block_bytes(store)) {
            bytes = left;
        }
    }
    for (uint32_t i = 0; i < store->slots; ++i) {
        uint32_t phase = store->segments[i].phase;

        if (phase == VSR_IO_SEGMENT_FREE || phase == VSR_IO_SEGMENT_FREEING ||
            phase == VSR_IO_SEGMENT_FLUSHING) {
            bytes += store->costs.usable;
        }
    }
    return bytes;
}

/* The ops of the log that still owe records: those whose result isn't stored,
 * and in a witness, which stores none, those above the commitment it stored. */
static uint64_t log_open(const struct log_ahead *ahead)
{
    const uint64_t done =
        ahead->role == VSR_MEMBER_WITNESS ? ahead->committed : ahead->results;

    return ahead->end > done + 1 ? ahead->end - 1 - done : 0;
}

/* What the log still has to take without one new entry: the records kept back,
 * and those of the open ops. A full member stores a commitment and a result for
 * each, a witness the commitment alone, and either may store each one again
 * (decisions/uncommitted-tail-moves). */
static uint64_t log_owes(const struct vsr_io_store *store,
                         const struct log_ahead *ahead)
{
    const bool witness = ahead->role == VSR_MEMBER_WITNESS;

    return store->costs.reserve +
           log_open(ahead) *
               ((witness ? store->costs.record : store->costs.apply) +
                store->costs.copy);
}

/* The open ops that the allocated slots take at most: those that a move leaves
 * room behind, once every other slot freed (decisions/uncommitted-tail-moves).
 * The rest of the current segment doesn't count, since a move doesn't give it
 * back. */
static uint64_t log_open_max(const struct vsr_io_store *store)
{
    uint64_t slots = store->slots > 0 ? store->slots - 1 : 0;
    uint64_t bytes = slots * store->costs.usable;

    return bytes > store->costs.reserve
               ? (bytes - store->costs.reserve) / store->costs.entry
               : 0;
}

/* The bytes of `log_takes` that nothing claims yet. */
static uint64_t log_left(const struct vsr_io_store *store,
                         const struct log_ahead *ahead)
{
    uint64_t takes = log_takes(store);
    uint64_t owes = ahead->bytes + log_owes(store, ahead);

    return takes > owes ? takes - owes : 0;
}

uint64_t vsr_io_store_entry_room(const struct vsr_io_store *store)
{
    struct log_ahead ahead;
    uint64_t rows;
    uint64_t room;
    uint64_t open;

    if (store->state == VSR_IO_STORE_FAILED) {
        return UINT64_MAX; /* The next STORE says so. */
    }
    if (store->state != VSR_IO_STORE_READY) {
        return 0;
    }
    ahead = log_ahead(store);
    rows = ahead.end > ahead.retained ? ahead.end - ahead.retained : 0;
    if (rows >= store->options.max_entries) {
        return 0;
    }
    rows = store->options.max_entries - rows;
    room = log_left(store, &ahead) / store->costs.entry;
    if (room > rows) {
        room = rows;
    }
    open = log_open(&ahead);
    open = open < log_open_max(store) ? log_open_max(store) - open : 0;
    return room < open ? room : open;
}

bool vsr_io_store_client_room(const struct vsr_io_store *store, uint64_t *room)
{
    if (store->state != VSR_IO_STORE_READY) {
        return false;
    }
    for (uint32_t i = 0; i < store->stores_count; ++i) {
        const struct vsr_store *held =
            store
                ->stores[ring_slot(store->stores_head, i,
                                   store->limits.operations)]
                .transaction;

        for (uint32_t k = 0; k < held->count; ++k) {
            if (held->changes[k].type == VSR_STORE_APPEND) {
                return false;
            }
        }
    }
    *room = store->clients_count < store->options.max_clients
                ? store->options.max_clients - store->clients_count
                : 0;
    return true;
}

/* Whether the log is to grow before a STORE waits for it: it will take no entry
 * once another slot's worth is gone, or its open ops come within a slot's worth
 * of their bound, and it may have more slots. */
static bool growth_due(const struct vsr_io_store *store)
{
    struct log_ahead ahead;

    if (store->state != VSR_IO_STORE_READY ||
        store->slots >= store->options.max_segments) {
        return false;
    }
    ahead = log_ahead(store);
    /* A slot more raises the bound on the open ops by this many. */
    return log_left(store, &ahead) < store->costs.usable + store->costs.entry ||
           log_open(&ahead) + store->costs.usable / store->costs.entry >=
               log_open_max(store);
}

/* Fails the head STORE (which `pending` is) with `status` and fences the
 * store: a non-OK STORE completion fences the replica (vsr.h). */
static void store_abort(struct vsr_io_store *store,
                        const struct vsr_io_pending_store *pending,
                        int32_t status)
{
    uint64_t op = pending->op;

    STORE_ASSERT(pending == stores_at(store, 0));
    stores_pop(store);
    complete(store, op, status, NONE, NULL);
    store_fail(store, status);
}

/* A growth that is not out, and that failed maybe, is not asked for again once
 * no STORE is held for it and the log has room without it. */
static void growth_drop(struct vsr_io_store *store)
{
    if (store->growth == GROWTH_ALLOCATING && store->file_op != FILE_GROW &&
        store->growth_wanted == 0 && !growth_due(store)) {
        store->growth = GROWTH_NONE;
        store->growth_failed = TRY_OK;
        wait_clear(store, VSR_IO_STORE_WAIT_GROWTH);
    }
}

/* The bytes n record bytes take in the current segment: n, plus the
 * padding that closes the ring's last block when they do not fit before
 * the wrap (ring_wrap pads to the block, in the file too). */
static uint64_t pack_needs(const struct vsr_io_store *store, uint64_t n)
{
    uint64_t block = block_bytes(store);

    if (store->head % store->ring_size + n > store->ring_size &&
        store->head % block != 0) {
        return n + block - store->head % block;
    }
    return n;
}

/* Tries to pack the head STORE: the versions table's room, the base file it
 * may wait for, the segment fit, the slot supply (freeing, then growth), the
 * ring and write-behind holds (store.md, "Packing"), then the
 * copy and the indexes. False when it must stay held, or when it was
 * failed and the store fenced. */
static bool store_pack(struct vsr_io_store *store,
                       struct vsr_io_pending_store *pending)
{
    uint64_t n = pending->bytes;
    bool seal = store->current == NONE ||
                store->segments[store->current].used + pack_needs(store, n) >
                    store->options.segment_bytes;
    uint32_t slot = NONE;
    struct vsr_io_extent *newest;
    unsigned char *at;
    uint64_t offset;
    size_t written = 0;
    int32_t status;
    int rc;

    if (versions_hold(store, pending) || base_hold(store, pending)) {
        return false;
    }
    if (seal) {
        slot = segment_free_slot(store);
        if (slot == NONE) {
            vsr_io_store_free_segments(store);
            slot = segment_free_slot(store);
        }
        store->growth_wanted = slot == NONE ? 1 : 0;
        if (slot == NONE) {
            bool growing =
                store->growth != GROWTH_NONE && store->growth_failed == TRY_OK;

            if (store->growth == GROWTH_NONE &&
                store->slots < store->options.max_segments) {
                store->growth = GROWTH_ALLOCATING;
            } else if (!slot_coming(store)) {
                /* Nothing under way can free a slot: only a later STORE
                 * could, and it is held behind this one. */
                store_abort(store, pending, VSR_IO_FAILED);
            } else if (!growing && !segment_freeing(store) &&
                       reclaim_pending(store) &&
                       store->written > store->flushed) {
                /* A floor term waits for the media
                 * (decisions/freeing-floor): the flush that advances it may
                 * free a slot (the writes' completions come back here
                 * otherwise). */
                flush_request(store);
            }
            return false;
        }
        growth_drop(store);
    }
    if (pack_end(store, seal, n) > media_floor(store) + store->ring_size) {
        /* Bytes not on media would be overwritten. */
        if (written_floor(store) > media_floor(store)) {
            flush_request(store);
        }
        return false;
    }
    if (store->head - written_floor(store) >
        store->options.write_behind_bytes) {
        return false; /* Backpressure. */
    }
    if (seal) {
        segment_seal(store);
        segment_open(store, slot);
    }
    ring_wrap(store, n);
    offset = store->file_head;
    at = ring_append(store, n);
    rc = vsr_io_codec_put_record(pending->transaction, store->generation,
                                 store->run, store->durable, at, (size_t)n,
                                 &written);
    STORE_ASSERT(rc == VSR_OK && written == n);
    (void)rc;
    newest = extent_newest(store); /* ring_append needs it: never NULL. */
    STORE_ASSERT(newest != NULL);
    if (newest != NULL) {
        newest->last_sequence = pending->sequence;
    }
    store->readable = pending->sequence;
    store->packed_since_durable = 1;
    if (!index_apply(store, offset, (uint32_t)n, at, &status)) {
        store_abort(store, pending, status);
        return false;
    }
    complete(store, pending->op, VSR_IO_OK, NONE, NULL);
    return true;
}

static void stores_drain(struct vsr_io_store *store)
{
    while (store->state == VSR_IO_STORE_READY && store->stores_count > 0 &&
           store_pack(store, stores_at(store, 0))) {
        stores_pop(store);
    }
}

int vsr_io_store_store(struct vsr_io_store *store, uint64_t op,
                       const struct vsr_store *transaction)
{
    struct vsr_io_pending_store *pending;
    size_t bytes = 0;
    int rc;

    if (store == NULL || op == 0 || transaction == NULL) {
        return VSR_EINVAL;
    }
    if (store->state == VSR_IO_STORE_FAILED) {
        complete(store, op, VSR_IO_FAILED, NONE, NULL);
        return VSR_OK;
    }
    if ((store->state != VSR_IO_STORE_READY &&
         store->state != VSR_IO_STORE_CREATING) ||
        transaction->sequence != next_sequence(store) ||
        store->stores_count == store->limits.operations) {
        return VSR_EINVAL;
    }
    rc = vsr_io_codec_record_bytes(transaction, &store->limits, &bytes);
    if (rc == VSR_EINVAL) {
        return VSR_EINVAL;
    }
    if (rc != VSR_OK || bytes > store->max_record_bytes) {
        /* Impossible for a core within its limits (store-format.md,
         * "Record"). */
        complete(store, op, VSR_IO_FAILED, NONE, NULL);
        store_fail(store, VSR_IO_FAILED);
        return VSR_OK;
    }
    /* The core took it off both numbers when it emitted it. */
    store->room_given = 0;
    store->client_room_given = 0;
    pending = stores_at(store, store->stores_count);
    store->stores_count++;
    pending->op = op;
    pending->transaction = transaction;
    pending->sequence = transaction->sequence;
    pending->bytes = bytes;
    stores_drain(store);
    return VSR_OK;
}

/* -------------------------------------------------------------------------
 * SYNC and flushes
 * ---------------------------------------------------------------------- */

/* The sequence every transaction at or below which is durable now. */
static uint64_t durable_now(const struct vsr_io_store *store)
{
    return flushes(store) ? store->flushed : store->written;
}

/* The RECLAIM revision applies as far as the sequence on media, since a crash
 * brings back any revision from it on (the recovered sequence is at least it,
 * decisions/recovery-flush-and-resume), and the rest as it advances; the
 * floor's client base term is the base as of that sequence
 * (decisions/freeing-floor). Then whatever the floor allows frees. */
static void reclaim_apply(struct vsr_io_store *store)
{
    uint64_t media = durable_now(store);
    uint64_t target = store->reclaim < media ? store->reclaim : media;

    if (store->client_base_pending != 0 &&
        store->client_base_pending <= media) {
        store->client_base_floor = store->client_base;
        store->client_base_pending = 0;
    }
    if (target > store->reclaimed) {
        store->reclaimed = target;
        revisions_reclaim(store, target);
    }
    vsr_io_store_free_segments(store);
}

/* True while a RECLAIM, or a client base change, waits for the media
 * sequence to reach it: a flush may free a slot then. */
static bool reclaim_pending(const struct vsr_io_store *store)
{
    uint64_t target =
        store->reclaim < store->readable ? store->reclaim : store->readable;

    return store->reclaimed < target || store->client_base_pending != 0;
}

/* The client base changed at revision `at`: the floor's base term
 * follows once that revision is on media, and at once when the base went
 * down (the floor is then right for the revisions on either side). */
static void base_mark(struct vsr_io_store *store, uint64_t at)
{
    if (at > durable_now(store)) {
        store->client_base_pending = at;
        if (store->client_base < store->client_base_floor) {
            store->client_base_floor = store->client_base;
        }
    } else {
        store->client_base_floor = store->client_base;
        store->client_base_pending = 0;
    }
}

static bool replicated(const struct vsr_io_store *store)
{
    return store->replica->options.durability == VSR_REPLICATED;
}

static void durable_raise(struct vsr_io_store *store, uint64_t sequence)
{
    if (sequence > store->durable) {
        store->durable = sequence;
        store->packed_since_durable = 0;
    }
}

/* Completes the SYNCs satisfied so far, in emission order. They raise the
 * durable floor. In replicated mode it also follows the sequence on media
 * between explicit SYNCs (decisions/durable-floor). */
static void syncs_settle(struct vsr_io_store *store)
{
    uint64_t durable = durable_now(store);

    if (replicated(store)) {
        durable_raise(store, durable);
    }
    while (store->syncs_count > 0 && syncs_at(store, 0)->sequence <= durable) {
        struct vsr_io_pending_sync *sync = syncs_at(store, 0);

        durable_raise(store, sync->sequence);
        complete(store, sync->op, VSR_IO_OK, NONE, NULL);
        syncs_pop(store);
    }
    if (flushes(store) && store->syncs_count > 0 &&
        store->flush_pending == FLUSH_NONE && store->flush_slot == NONE &&
        store->flush_deadline == VSR_NO_DEADLINE) {
        /* A batch that waited through a flush needs the next one. */
        store->flush_pending = FLUSH_DUE;
    }
}

int vsr_io_store_sync(struct vsr_io_store *store, uint64_t op,
                      uint64_t sequence)
{
    struct vsr_io_pending_sync *sync;

    if (store == NULL || op == 0) {
        return VSR_EINVAL;
    }
    if (store->state == VSR_IO_STORE_FAILED) {
        complete(store, op, VSR_IO_FAILED, NONE, NULL);
        return VSR_OK;
    }
    if ((store->state != VSR_IO_STORE_READY &&
         store->state != VSR_IO_STORE_CREATING) ||
        sequence == 0 || sequence >= next_sequence(store) ||
        store->syncs_count == store->limits.operations) {
        return VSR_EINVAL;
    }
    sync = syncs_at(store, store->syncs_count);
    store->syncs_count++;
    sync->op = op;
    sync->sequence = sequence;
    if (sequence > store->flush_target) {
        store->flush_target = sequence;
    }
    if (flushes(store) && sequence > store->flushed &&
        store->flush_pending == FLUSH_NONE && store->flush_slot == NONE &&
        store->flush_deadline == VSR_NO_DEADLINE) {
        store->flush_pending = FLUSH_WANTED; /* Else the flush out decides. */
    }
    syncs_settle(store);
    return VSR_OK;
}

static uint64_t flush_interval(const struct vsr_io_store *store)
{
    return store->options.flush_interval_ns != 0
               ? store->options.flush_interval_ns
               : STORE_FLUSH_INTERVAL_NS;
}

/* -------------------------------------------------------------------------
 * Writes: planning and completion
 * ---------------------------------------------------------------------- */

static struct vsr_io_write *write_at(const struct vsr_io_store *store,
                                     uint32_t i)
{
    return &store->writes[ring_slot(store->writes_head, i,
                                    store->options.inflight_writes)];
}

/* The first extent with bytes at or after `issued`, which moves over the
 * gap a wrap left so that unissued bytes are counted exactly; NULL when
 * everything packed was issued. */
static struct vsr_io_extent *issue_extent(struct vsr_io_store *store)
{
    for (uint32_t i = 0; i < store->extents_count; ++i) {
        struct vsr_io_extent *extent = extent_at(store, i);

        if (extent->segment != NONE &&
            extent->ring_offset + extent->length > store->issued) {
            if (store->issued < extent->ring_offset) {
                store->issued = extent->ring_offset;
            }
            return extent;
        }
    }
    return NULL;
}

/* The longest write: what the write-behind hold leaves unissued at most. Only
 * the bytes written again after a failed flush can be more, and are then cut
 * into several writes (decisions/no-split-writes). */
static uint64_t write_limit(const struct vsr_io_store *store)
{
    uint64_t block = block_bytes(store);

    return (store->options.write_behind_bytes + store->max_record_bytes +
            block) /
           block * block;
}

/* Plans the next write of [issued, head): the first extent with bytes to
 * issue, cut at the extent's end; a segment header is a write of its own,
 * and the records after it wait for the header's completion. The newest
 * extent is padded to a block first. Returns the entry or NULL. */
static struct vsr_io_write *write_plan(struct vsr_io_store *store)
{
    struct vsr_io_extent *extent;
    struct vsr_io_write *write;
    uint64_t begin;
    uint64_t end;
    uint32_t index;

    if (store->writes_count == store->options.inflight_writes) {
        return NULL;
    }
    extent = issue_extent(store);
    if (extent == NULL) {
        return NULL;
    }
    begin = store->issued;
    index = ring_slot(store->writes_head, store->writes_count,
                      store->options.inflight_writes);
    write = &store->writes[index];
    if (begin == extent->ring_offset && extent->header != 0) {
        end = begin + store->header_bytes;
    } else {
        if (store->segments[extent->segment].phase == VSR_IO_SEGMENT_HEADER) {
            return NULL; /* Records wait for the header's write. */
        }
        if (extent == extent_newest(store)) {
            ring_pad(store);
        }
        end = extent->ring_offset + extent->length;
        if (end == begin) {
            return NULL; /* Nothing packed since the last write. */
        }
        if (end - begin > write_limit(store)) {
            end = begin + write_limit(store);
        }
    }
    memset(write, 0, sizeof(*write));
    write->slot = NONE;
    if (begin == extent->ring_offset && extent->header != 0) {
        write->header = 1;
        write->last_sequence = NO_SEQUENCE;
        store->segments[extent->segment].header_write = index;
    } else {
        /* The records of a write that was cut count with the last one. */
        write->last_sequence = end == extent->ring_offset + extent->length
                                   ? extent->last_sequence
                                   : NO_SEQUENCE;
    }
    STORE_ASSERT(begin % block_bytes(store) == 0 &&
                 end % block_bytes(store) == 0 && end > begin &&
                 end - begin <= STORE_WRITE_MAX_BYTES);
    write->state = WRITE_PENDING;
    write->ring_begin = begin;
    write->ring_end = end;
    write->file_offset = extent->file_offset + (begin - extent->ring_offset);
    write->segment = extent->segment;
    store->issued = end;
    store->writes_count++;
    return write;
}

static uint32_t writes_inflight(const struct vsr_io_store *store)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < store->writes_count; ++i) {
        count += write_at(store, i)->state == WRITE_INFLIGHT ? 1 : 0;
    }
    return count;
}

/* The oldest write that failed and is not out again, or NULL. */
static struct vsr_io_write *write_again(const struct vsr_io_store *store)
{
    for (uint32_t i = 0; i < store->writes_count; ++i) {
        if (write_at(store, i)->state == WRITE_PENDING) {
            return write_at(store, i);
        }
    }
    return NULL;
}

/* True from the failure of a record, header or superblock write until the
 * same write succeeds: nothing new is issued behind it. */
static bool writes_failing(const struct vsr_io_store *store)
{
    for (uint32_t i = 0; i < store->writes_count; ++i) {
        if (write_at(store, i)->failed != TRY_OK) {
            return true;
        }
    }
    return store->superblock_failed != TRY_OK;
}

/* An operation of the write path succeeded: its wait is over, and the delays
 * start over, once nothing of it is left that failed. */
static void write_path_worked(struct vsr_io_store *store)
{
    if (!writes_failing(store) && store->flush_failed == TRY_OK) {
        wait_clear(store, VSR_IO_STORE_WAIT_WRITE);
    }
}

/* After a failed flush, once nothing is out any more: what the last good
 * flush didn't cover is to be written again, from the ring, and so is the
 * superblock, into the copy it went to, since the other one is the good one
 * (decisions/failed-flush-writes-again). A slot whose superblock was on its
 * way to the media waits for the new one. */
static void rewind_try(struct vsr_io_store *store)
{
    if (store->rewinding == 0 || store->state != VSR_IO_STORE_READY ||
        writes_inflight(store) > 0 || store->superblock_pending != 0) {
        return;
    }
    for (uint32_t i = 0; i < store->options.inflight_writes; ++i) {
        store->writes[i].state = WRITE_FREE;
        store->writes[i].failed = TRY_OK;
    }
    store->writes_count = 0;
    store->rewinding = 0;
    store->rewritten = store->issued;
    store->issued = store->flushed_floor;
    (void)issue_extent(store);
    if (store->superblock_revision == store->superblock_flushed) {
        return;
    }
    for (uint32_t i = 0; i < store->slots; ++i) {
        if (store->segments[i].phase == VSR_IO_SEGMENT_FLUSHING) {
            store->segments[i].phase = VSR_IO_SEGMENT_FREEING;
        }
    }
    if (store->superblock_failed == TRY_OK) {
        store->superblock_next =
            (store->superblock_next + 1) % STORE_SUPERBLOCKS;
        store->superblock_dirty = 1;
    }
}

/* Asks for a flush once half the ring waits for one, so that no STORE waits
 * for the flush that lets the ring go round (decisions/tail-ring). */
static void flush_ahead(struct vsr_io_store *store)
{
    if (store->state == VSR_IO_STORE_READY &&
        written_floor(store) - media_floor(store) > store->ring_size / 2) {
        flush_request(store);
    }
}

/* What is on media when the store becomes READY: all it has written. */
static void ready(struct vsr_io_store *store)
{
    store->state = VSR_IO_STORE_READY;
    store->flushed_floor = written_floor(store);
    store->superblock_flushed = store->superblock_revision;
}

/* The empty store exists, whole and under its name on media
 * (decisions/log-created-aside): what NEW and JOIN expect. */
static void creation_done(struct vsr_io_store *store)
{
    ready(store);
    if (store->recovery.load_op != 0) {
        complete(store, store->recovery.load_op, VSR_IO_NOT_FOUND, NONE, NULL);
        store->recovery.load_op = 0;
    }
}

/* A record or header write completed: the segment opens when its header
 * is on disk, then `written` follows the contiguous completed prefix, which
 * ends at a write that failed and goes out again. */
static void write_done(struct vsr_io_store *store, uint32_t index,
                       int32_t result)
{
    struct vsr_io_write *write = &store->writes[index];
    struct vsr_io_segment *segment = &store->segments[write->segment];

    STORE_ASSERT(write->state == WRITE_INFLIGHT);
    write->state = WRITE_PENDING;
    write->slot = NONE;
    if (open_waits(store, result)) {
        creation_restart(store);
        return;
    }
    if (result < 0 || (uint64_t)result != write->ring_end - write->ring_begin) {
        /* A short one is no better: all of it goes out again. */
        try_failed(store, VSR_IO_STORE_WAIT_WRITE, &write->failed,
                   result < 0 ? result : -EIO);
    } else {
        write->state = WRITE_COMPLETE;
        write->failed = TRY_OK;
        write_path_worked(store);
        if (write->header != 0) {
            segment->header_write = NONE;
            if (segment->phase == VSR_IO_SEGMENT_HEADER) {
                segment->phase = VSR_IO_SEGMENT_OPEN;
            }
            if (store->state == VSR_IO_STORE_CREATING) {
                store->creation = CREATION_FLUSH;
                vsr_io_store_resumed(store);
            }
        }
    }
    if (store->rewinding != 0) {
        return; /* It is written again whatever became of it. */
    }
    while (store->writes_count > 0 &&
           write_at(store, 0)->state == WRITE_COMPLETE) {
        struct vsr_io_write *oldest = write_at(store, 0);

        if (oldest->last_sequence > store->written) {
            store->written = oldest->last_sequence;
        }
        oldest->state = WRITE_FREE;
        store->writes_head =
            ring_slot(store->writes_head, 1, store->options.inflight_writes);
        store->writes_count--;
    }
    if (store->writes_count == 0) {
        (void)issue_extent(store); /* Nothing unwritten before a gap. */
    }
    if (!flushes(store)) {
        reclaim_apply(store); /* written is on media. */
    }
    flush_ahead(store);
    syncs_settle(store);
}

/* A flush the store wants for itself (FLUSHING slots wait for one issued
 * after their superblock write completed, or a floor term for the media,
 * decisions/freeing-floor; the ring needs room, decisions/tail-ring; one
 * failed): issued as soon as none is out, without waiting for flush_target,
 * which a SYNC of a STORE held for a slot would never let the written
 * sequence reach. */
static void flush_request(struct vsr_io_store *store)
{
    if (flushes(store) && store->flush_slot == NONE) {
        store->flush_own = 1;
    }
}

/* The flush of a recovery's stage is done, or isn't needed. */
static void recovery_flushed(struct vsr_io_store *store)
{
    if (store->recovery.stage == RECOVERY_FLUSH) {
        store->recovery.stage = RECOVERY_SUPERBLOCK;
    } else if (store->start_mode == VSR_START_RECOVER) {
        store->recovery.stage = RECOVERY_STRAYS;
        listing_start(store);
    } else {
        store->recovery.stage = RECOVERY_DIR_SYNC;
    }
}

static void flush_done(struct vsr_io_store *store, uint64_t covered,
                       int32_t result)
{
    store->flush_slot = NONE;
    if (open_waits(store, result)) {
        return; /* A recovery's, whose stage stays. */
    }
    if (result < 0) {
        /* A later flush that succeeds says nothing of the bytes this one
         * lost: nothing counts as written until it is written again, and the
         * next flush follows that. */
        try_failed(store, VSR_IO_STORE_WAIT_WRITE, &store->flush_failed,
                   result);
        if (store->state == VSR_IO_STORE_READY) {
            store->rewinding = 1;
            store->written = store->flushed;
            store->freeing_flush = FREEING_FLUSH_NONE;
            flush_request(store);
        }
        return;
    }
    store->flush_failed = TRY_OK;
    write_path_worked(store);
    if (store->flush_end > store->flushed_floor) {
        store->flushed_floor = store->flush_end;
    }
    store->superblock_flushed = store->flush_revision;
    if (store->state == VSR_IO_STORE_RECOVERING) {
        recovery_flushed(store);
        vsr_io_store_resumed(store);
    }
    if (covered > store->flushed) {
        store->flushed = covered;
    }
    if (store->freeing_flush == FREEING_FLUSH_INFLIGHT) {
        /* The superblock naming the new start segment is on media: the
         * slots it no longer names may be reused (decisions/freeing-floor). */
        for (uint32_t i = 0; i < store->slots; ++i) {
            if (store->segments[i].phase == VSR_IO_SEGMENT_FLUSHING) {
                store->segments[i].phase = VSR_IO_SEGMENT_FREE;
            }
        }
        store->freeing_flush = FREEING_FLUSH_NONE;
    } else if (store->freeing_flush == FREEING_FLUSH_WANTED) {
        flush_request(store); /* This one was issued before the write. */
    }
    reclaim_apply(store);
    flush_ahead(store);
    syncs_settle(store);
}

/* A superblock write of `length` bytes, carrying `floor`, completed. */
static void superblock_done(struct vsr_io_store *store, uint32_t length,
                            uint64_t floor, int32_t result)
{
    store->superblock_pending = 0;
    if (open_waits(store, result)) {
        if (store->state == VSR_IO_STORE_CREATING) {
            creation_restart(store);
        } else {
            /* The same write again: the other copy is the good one. */
            store->superblock_next =
                (store->superblock_next + 1) % STORE_SUPERBLOCKS;
            store->superblock_revision--;
        }
        return;
    }
    if (result < 0 || (uint32_t)result != length) {
        try_failed(store, VSR_IO_STORE_WAIT_WRITE, &store->superblock_failed,
                   result < 0 ? result : -EIO);
        return;
    }
    store->superblock_failed = TRY_OK;
    write_path_worked(store);
    if (store->state == VSR_IO_STORE_RECOVERING) {
        store->recovery.stage = RECOVERY_FLUSH_AGAIN;
    }
    if (store->state != VSR_IO_STORE_READY) {
        vsr_io_store_resumed(store);
    }
    if (floor > store->superblock_floor) {
        store->superblock_floor = floor;
        if (flushes(store) && store->state == VSR_IO_STORE_READY) {
            /* The floor (the idle write of decisions/durable-floor, or one a
             * growth or freeing write carried) is on media only once a flush
             * issued from now on completed, which the store asks for
             * itself, like a freed slot's superblock (decisions/freeing-floor);
             * recovery's own write is flushed by its FLUSH_AGAIN step. */
            store->freeing_flush = FREEING_FLUSH_WANTED;
            flush_request(store);
        }
    }
    if (store->growth == GROWTH_SUPERBLOCK) {
        store->slots = file_slots(store);
        store->growth = GROWTH_NONE;
    }
    /* The superblock naming a present start segment is written: the slots
     * freed before this write may be reused once it is on media, which O_DSYNC
     * made it, and which in FDATASYNC mode a flush issued from now on makes it
     * (store-format.md, "Freeing"; decisions/freeing-floor). A slot freed
     * after it was issued set superblock_dirty again and waits for the next
     * write. */
    if (store->superblock_dirty != 0) {
        return;
    }
    for (uint32_t i = 0; i < store->slots; ++i) {
        if (store->segments[i].phase == VSR_IO_SEGMENT_FREEING) {
            if (flushes(store)) {
                store->segments[i].phase = VSR_IO_SEGMENT_FLUSHING;
                store->freeing_flush = FREEING_FLUSH_WANTED;
            } else {
                store->segments[i].phase = VSR_IO_SEGMENT_FREE;
            }
        }
    }
    if (store->freeing_flush == FREEING_FLUSH_WANTED) {
        flush_request(store);
    }
}

static void recovery_fail(struct vsr_io_store *store, int32_t status);
static void recovery_finish(struct vsr_io_store *store);
static void aside_start(struct vsr_io_store *store);
static void aside_advance(struct vsr_io_store *store);
static void creation_listed(struct vsr_io_store *store);
static void recovery_used(struct vsr_io_store *store);
static void recovery_strays(struct vsr_io_store *store);

static void file_done(struct vsr_io_store *store, uint32_t op, uint64_t cookie,
                      int32_t result)
{
    store->file_op = FILE_NONE;
    if (open_waits(store, result)) {
        if (op == FILE_DIR) {
            vsr_io_engine_slot_free(store_replica(store)->io, (uint32_t)cookie);
        } else if (op == FILE_CREATE || op == FILE_ALLOCATE ||
                   op == FILE_FLUSH) {
            creation_restart(store);
        }
        return;
    }
    if (store->state != VSR_IO_STORE_READY &&
        !(op == FILE_LIST && store->state == VSR_IO_STORE_CREATING) &&
        (result >= 0 || (op == FILE_PROBE && result == -ENOENT))) {
        vsr_io_store_resumed(store);
    }
    switch (op) {
    case FILE_DIR:
        if (result < 0) {
            vsr_io_engine_slot_free(store_replica(store)->io, (uint32_t)cookie);
            store->error = result;
            store_fail(store, VSR_IO_FAILED);
            return;
        }
        store->dir_slot = (uint32_t)cookie; /* Open until the detach. */
        return;
    case FILE_PROBE:
        if (result >= 0) {
            /* An existing log is read under every start mode: NEW and JOIN
             * are refused over one with a record and get NOT_FOUND for an
             * empty one (decisions/recover-missing-log). */
            store->log_slot = (int32_t)store->file_slot;
            store->state = VSR_IO_STORE_RECOVERING;
            store->recovery.stage = RECOVERY_STAT;
            return;
        }
        if (result != -ENOENT) {
            store->error = result;
            store_fail(store, VSR_IO_FAILED);
            return;
        }
        if (store->start_mode == VSR_START_RECOVER) {
            aside_start(store); /* What an earlier log left. */
        } else {
            store->state = VSR_IO_STORE_RECOVERING;
            store->recovery.stage = RECOVERY_USED;
            listing_start(store);
        }
        return;
    case FILE_UNLINK:
        /* One that fails leaves the stray to the next start. */
        if (result >= 0) {
            store->listing.changed = 1;
        }
        recovery_strays(store);
        return;
    case FILE_LIST:
    case FILE_CLOSE:
    case FILE_ASIDE:
        if (result < 0) {
            store->error = result;
            recovery_fail(store, VSR_IO_FAILED);
            return;
        }
        if (op == FILE_LIST) {
            store->listing.filled = (uint32_t)result;
            store->listing.at = 0;
        }
        if (store->state == VSR_IO_STORE_CREATING) {
            creation_listed(store);
        } else if (store->state == VSR_IO_STORE_SETTING_ASIDE) {
            aside_advance(store);
        } else if (store->recovery.stage == RECOVERY_USED) {
            recovery_used(store);
        } else {
            recovery_strays(store);
        }
        return;
    case FILE_CREATE:
        if (result < 0) {
            store->error = result;
            store_fail(store, VSR_IO_FAILED);
            return;
        }
        store->log_slot = (int32_t)store->file_slot;
        return;
    case FILE_ALLOCATE:
        if (result < 0) {
            store->error = result;
            store_fail(store, VSR_IO_FAILED);
            return;
        }
        store->file_size += cookie; /* The chunk allocated. */
        return;
    case FILE_FLUSH:
    case FILE_RENAME:
        if (result < 0) {
            store->error = result;
            store_fail(store, VSR_IO_FAILED);
            return;
        }
        store->creation =
            op == FILE_FLUSH ? CREATION_RENAME : CREATION_DIR_SYNC;
        return;
    case FILE_DIR_SYNC:
        if (result < 0) {
            store->error = result;
            recovery_fail(store, VSR_IO_FAILED); /* A creation's as well. */
            return;
        }
        if (store->state == VSR_IO_STORE_CREATING) {
            creation_done(store);
        } else if (store->state == VSR_IO_STORE_SETTING_ASIDE) {
            aside_advance(store);
        } else {
            recovery_finish(store);
        }
        return;
    case FILE_STAT:
        if (result < 0) {
            store->error = result;
            recovery_fail(store, VSR_IO_FAILED);
            return;
        }
        store->file_size =
            ((const struct statx *)(void *)store->ring)->stx_size;
        store->recovery.stage = RECOVERY_SUPERBLOCKS;
        return;
    case FILE_GROW:
        if (result < 0) {
            if (store->growth_wanted == 0 && !growth_due(store) &&
                vsr_io_store_fault(result) != VSR_IO_STORE_FAULT_ERROR) {
                growth_drop(store); /* Slots freed meanwhile. */
                return;
            }
            try_failed(store, VSR_IO_STORE_WAIT_GROWTH, &store->growth_failed,
                       result);
            return;
        }
        store->growth_failed = TRY_OK;
        wait_clear(store, VSR_IO_STORE_WAIT_GROWTH);
        store->file_size += store->options.segment_bytes;
        store->growth = GROWTH_SUPERBLOCK;
        store->superblock_dirty = 1;
        return;
    default:
        STORE_ASSERT(false);
        return;
    }
}

/* -------------------------------------------------------------------------
 * Executor records
 * ---------------------------------------------------------------------- */

/* Fills `sqe` with a FIXED_FILE operation on the log. */
static void log_sqe(const struct vsr_io_store *store, struct vsr_io_sqe *sqe,
                    uint8_t opcode, uint64_t user_data)
{
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = opcode;
    sqe->flags = VSR_IO_SQE_FIXED_FILE;
    sqe->fd = store->log_slot;
    sqe->user_data = user_data;
}

static uint32_t take_slot(struct vsr_io *io, uint8_t kind, uint32_t replica,
                          uint32_t sub, uint64_t cookie)
{
    return vsr_io_slots_alloc(&io->slots, kind, 1, replica, sub, cookie);
}

/* Issues file operation `op`, a full FSYNC of registered file `fd`. */
static bool prepare_fsync(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_store *store, struct vsr_io_sqe *sqe,
                          uint32_t op, int32_t fd)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_FILE, replica, op, 0);

    if (slot == NONE) {
        return false;
    }
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_FSYNC;
    sqe->flags = VSR_IO_SQE_FIXED_FILE;
    sqe->fd = fd;
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    store->file_op = op;
    return true;
}

/* -------------------------------------------------------------------------
 * Loads
 *
 * A LOAD is resolved against the indexes when it is accepted
 * (decisions/one-client-record-version): the records it needs go to load_refs.
 * When every record is hot and a lease and a slab are free the result is built
 * at once from a copy of the records in the slab (decisions/hot-load-copies);
 * otherwise the load queues, a hot one for a lease and a slab, a cold one for
 * the single read in flight per replica (decisions/max-record-bytes), which
 * brings the block-aligned range covering its records into a pool slab. The
 * lease holds the slab either way. Every result, an empty one included, is a
 * vsr_loaded graph in the lease's region.
 * ---------------------------------------------------------------------- */

/* The slot a log offset lies in, or NONE for the superblocks. */
static uint32_t segment_of(const struct vsr_io_store *store, uint64_t offset)
{
    uint64_t fixed = STORE_SUPERBLOCKS * block_bytes(store);

    if (offset < fixed) {
        return NONE;
    }
    return (uint32_t)((offset - fixed) / store->options.segment_bytes);
}

/* True while the log holds the record of `sequence` at `offset`: its slot
 * still holds the segment it was packed into. A freed slot may be
 * rewritten, and a reused one holds later sequences only, whose ring
 * extents cover the old record's file range with other bytes. Only a
 * client's completed record outlives its segment: the base term of the
 * floor frees it once the base file holds it (store-format.md, "Freeing"). */
static bool record_live(const struct vsr_io_store *store, uint64_t offset,
                        uint64_t sequence)
{
    uint32_t slot = segment_of(store, offset);

    return slot < store->slots && store->segments[slot].number != 0 &&
           sequence >= store->segments[slot].first_sequence;
}

static void ref_set(struct vsr_io_load_ref *ref, uint64_t offset,
                    uint64_t sequence, uint32_t length, uint32_t change,
                    uint32_t index)
{
    memset(ref, 0, sizeof(*ref));
    ref->offset = offset;
    ref->sequence = sequence;
    ref->length = length;
    ref->change = change;
    ref->index = index;
}

/* LOG: the versions of [first, end) at the read's sequence, up to
 * max_count of them; the byte bound is applied when they are decoded. */
static int32_t resolve_log(const struct vsr_io_store *store,
                           struct vsr_io_pending_load *load,
                           struct vsr_io_load_ref *refs)
{
    const struct vsr_store_read *read = &load->read;
    uint64_t op = read->first;

    while (op < read->end && load->count < read->max_count) {
        const struct vsr_io_op_ref *ref = op_current(store, op);

        if (ref != NULL && ref->sequence <= read->sequence) {
            ref_set(&refs[load->count], ref->offset, ref->sequence, ref->length,
                    ref->change, ref->index);
        } else {
            const struct vsr_io_version *version =
                version_at(store, op, read->sequence);

            if (version == NULL) {
                break;
            }
            ref_set(&refs[load->count], version->offset, version->appended,
                    version->length, version->change, version->index);
        }
        load->count++;
        op++;
    }
    if (load->count == 0 && read->first < read->end) {
        return VSR_IO_NOT_FOUND;
    }
    return VSR_IO_OK;
}

/* CLIENT: the entry's completed record when the read's sequence covers
 * it (decisions/one-client-record-version); from the ring when still there,
 * else from the base file when it holds the record, else from the log. A record
 * whose slot was freed is no longer in the log (record_live). */
static int32_t resolve_client(const struct vsr_io_store *store,
                              struct vsr_io_pending_load *load,
                              struct vsr_io_load_ref *refs)
{
    const struct vsr_io_client *entry = client_find(store, load->read.client);
    const struct vsr_io_client_version *version;
    uint64_t ring;
    bool live;
    bool base;

    if (store->restored > load->read.sequence) {
        return VSR_IO_RETRY;
    }
    if (entry == NULL || entry->current.number == 0) {
        return VSR_IO_OK;
    }
    if (entry->current.sequence > load->read.sequence) {
        return VSR_IO_RETRY;
    }
    version = &entry->current;
    live = version->sequence != 0 &&
           record_live(store, version->offset, version->sequence);
    /* The base file holds the current record only up to the base: a later
     * CLIENTS record leaves base_offset naming the file's older one. */
    base = entry->base_offset != UINT64_MAX &&
           version->sequence <= store->client_base;
    if (live && extent_locate(store, version->offset, version->length, &ring)) {
        ref_set(&refs[0], version->offset, version->sequence, version->length,
                version->change, version->index);
    } else if (base) {
        ref_set(&refs[0], entry->base_offset, 0, 0, 0, 0);
        load->base = 1;
    } else if (live) {
        ref_set(&refs[0], version->offset, version->sequence, version->length,
                version->change, version->index);
    } else {
        return VSR_IO_CORRUPT; /* Only a base file held it, and none does. */
    }
    load->count = 1;
    return VSR_IO_OK;
}

/* REQUEST: the entry's retained entry at the read's sequence, walking
 * the previous links over the APPENDs after it. */
static int32_t resolve_request(const struct vsr_io_store *store,
                               struct vsr_io_pending_load *load,
                               struct vsr_io_load_ref *refs)
{
    const struct vsr_io_client *entry = client_find(store, load->read.client);
    const struct vsr_io_op_ref *ref;

    if (store->restored > load->read.sequence) {
        return VSR_IO_RETRY;
    }
    if (entry == NULL || entry->retained == 0) {
        return VSR_IO_OK;
    }
    if (store->reindexed > load->read.sequence) {
        return VSR_IO_RETRY;
    }
    ref = op_current(store, entry->retained);
    while (ref != NULL && ref->sequence > load->read.sequence) {
        ref = ref->previous >= store->retained_begin
                  ? op_current(store, ref->previous)
                  : NULL;
    }
    if (ref == NULL) {
        return VSR_IO_OK;
    }
    ref_set(&refs[0], ref->offset, ref->sequence, ref->length, ref->change,
            ref->index);
    load->count = 1;
    return VSR_IO_OK;
}

/* True when every record of the load is in the ring. */
static bool load_hot(const struct vsr_io_store *store,
                     const struct vsr_io_pending_load *load,
                     const struct vsr_io_load_ref *refs)
{
    if (load->base != 0) {
        return false;
    }
    for (uint32_t i = 0; i < load->count; ++i) {
        uint64_t ring;

        if (!extent_locate(store, refs[i].offset, refs[i].length, &ring)) {
            return false;
        }
    }
    return true;
}

/* Where a result's record bytes come from: a slab holding the file range
 * [offset, offset + length) (a cold read), or, when `hot`, the copies of
 * the records in the slab (load_copy), each at its ref's `copy`. */
struct load_source {
    const unsigned char *base;
    uint64_t offset;
    uint64_t length;
    bool hot;
};

/* Copies the records of a hot load into `slab`, each once (the entries of
 * one record are consecutive refs), at offsets that keep the wire alignment
 * of a record's start. The batch is cut before the record that would not fit
 * the slab, never before the first (the largest record fits a slab,
 * decisions/max-record-bytes). */
static void load_copy(const struct vsr_io_store *store,
                      struct vsr_io_pending_load *load,
                      struct vsr_io_load_ref *refs, unsigned char *slab,
                      uint64_t slab_bytes)
{
    uint64_t used = 0;
    uint32_t n = 0;

    for (; n < load->count; ++n) {
        struct vsr_io_load_ref *ref = &refs[n];
        struct vsr_io_piece piece;
        uint64_t at = round_up(used, VSR_IO_WIRE_ALIGN);

        if (n > 0 && ref->offset == refs[n - 1].offset) {
            ref->copy = refs[n - 1].copy;
            continue;
        }
        if (at + ref->length > slab_bytes) {
            STORE_ASSERT(n > 0);
            break;
        }
        if (!vsr_io_store_hot(store, ref->offset, ref->length, &piece)) {
            STORE_ASSERT(false); /* load_hot found it. */
            break;
        }
        memcpy(slab + at, piece.base, ref->length);
        ref->copy = (uint32_t)at;
        used = at + ref->length;
    }
    load->count = n;
}

/* The bytes of the record `ref` names, or NULL when the source does not
 * hold them all (a read short of the record). */
static const unsigned char *load_bytes(const struct load_source *source,
                                       const struct vsr_io_load_ref *ref)
{
    if (source->hot) {
        return source->base + ref->copy;
    }
    if (ref->offset < source->offset ||
        ref->offset - source->offset > source->length ||
        ref->length > source->length - (ref->offset - source->offset)) {
        return NULL;
    }
    return source->base + (ref->offset - source->offset);
}

/* Positions `payload` at change `change` of the record at `bytes`, whose
 * header must carry `sequence`; the payload CRC is checked when `check`
 * (bytes read back from the disk). */
static int32_t record_payload(const unsigned char *bytes, uint32_t length,
                              uint64_t sequence, bool check, uint32_t change,
                              struct vsr_io_cursor *payload)
{
    struct vsr_io_cursor cursor;
    struct vsr_io_wire_record header;
    struct vsr_io_wire_change changes[VSR_MAX_STORE_CHANGES];
    int32_t status = record_changes(bytes, length, &header, changes);

    if (status != VSR_IO_OK) {
        return status;
    }
    if (header.sequence != sequence || change >= header.count) {
        return VSR_IO_CORRUPT;
    }
    vsr_io_cursor_init_one(&cursor, bytes, length);
    if (check && (!vsr_io_cursor_skip(&cursor, sizeof(header)) ||
                  !vsr_io_codec_check_record(&cursor, &header))) {
        return VSR_IO_CORRUPT;
    }
    vsr_io_cursor_init_one(payload, bytes + changes[change].offset,
                           changes[change].length);
    return VSR_IO_OK;
}

/* Payload bytes of a loaded entry, for the read's byte bound. */
static uint64_t entry_bytes(const struct vsr_entry *entry)
{
    if (entry->type == VSR_REQUEST_COMMAND && entry->body != NULL) {
        return ((const struct vsr_blob *)entry->body)->size;
    }
    return 0;
}

/* Decodes the resolved entries of a LOG or REQUEST load into an array
 * from the region, stopping before the entry that would exceed the byte
 * bound (never before the first). */
static int32_t build_entries(const struct vsr_io_store *store,
                             const struct vsr_io_pending_load *load,
                             const struct vsr_io_load_ref *refs,
                             const struct load_source *source,
                             struct vsr_io_bump *region,
                             struct vsr_loaded *loaded)
{
    struct vsr_entry *entries = vsr_io_bump_alloc(
        region, load->count * sizeof(*entries), alignof(struct vsr_entry));
    uint64_t bytes = 0;
    uint32_t n = 0;

    if (entries == NULL) {
        return VSR_IO_FAILED;
    }
    for (; n < load->count; ++n) {
        const struct vsr_io_load_ref *ref = &refs[n];
        const unsigned char *at = load_bytes(source, ref);
        struct vsr_io_cursor payload;
        int32_t status;
        int rc;

        if (at == NULL) {
            return VSR_IO_CORRUPT;
        }
        status = record_payload(at, ref->length, ref->sequence, !source->hot,
                                ref->change, &payload);
        if (status != VSR_IO_OK) {
            return status;
        }
        rc = vsr_io_codec_get_entry_at(&payload, ref->index, &store->limits,
                                       region, &entries[n]);
        if (rc != VSR_OK) {
            return rc == VSR_ELIMIT ? VSR_IO_FAILED : VSR_IO_CORRUPT;
        }
        if (n > 0 && bytes + entry_bytes(&entries[n]) > load->read.max_bytes) {
            break;
        }
        bytes += entry_bytes(&entries[n]);
    }
    loaded->items = entries;
    loaded->count = n;
    return VSR_IO_OK;
}

/* Decodes the completed client record of a CLIENT load: from the log
 * record's CLIENTS change, or from the base file. */
static int32_t build_client(const struct vsr_io_store *store,
                            const struct vsr_io_pending_load *load,
                            const struct vsr_io_load_ref *ref,
                            const struct load_source *source,
                            struct vsr_io_bump *region,
                            struct vsr_loaded *loaded)
{
    struct vsr_client_record *record = vsr_io_bump_alloc(
        region, sizeof(*record), alignof(struct vsr_client_record));
    struct vsr_io_cursor payload;
    int rc;

    if (record == NULL) {
        return VSR_IO_FAILED;
    }
    if (load->base != 0) {
        /* The file record's length is in its header: the read brought
         * whatever follows the offset, up to a slab. */
        if (source->base == NULL || ref->offset < source->offset ||
            ref->offset - source->offset >= source->length) {
            return VSR_IO_CORRUPT;
        }
        vsr_io_cursor_init_one(&payload,
                               source->base + (ref->offset - source->offset),
                               source->length - (ref->offset - source->offset));
        rc = vsr_io_codec_get_clients_record(&payload, &store->limits, region,
                                             record);
    } else {
        const unsigned char *at = load_bytes(source, ref);
        int32_t status;

        if (at == NULL) {
            return VSR_IO_CORRUPT;
        }
        status = record_payload(at, ref->length, ref->sequence, !source->hot,
                                ref->change, &payload);
        if (status != VSR_IO_OK) {
            return status;
        }
        for (uint32_t i = 0; i < ref->index; ++i) {
            struct vsr_io_wire_client_record skipped;

            if (vsr_io_codec_skip_client_record(&payload, &skipped) != VSR_OK) {
                return VSR_IO_CORRUPT;
            }
        }
        rc = vsr_io_codec_get_client_record(&payload, &store->limits, region,
                                            record);
    }
    if (rc != VSR_OK) {
        return rc == VSR_ELIMIT ? VSR_IO_FAILED : VSR_IO_CORRUPT;
    }
    if (!id_equal(record->request.client, load->read.client)) {
        return VSR_IO_CORRUPT;
    }
    loaded->items = record;
    loaded->count = 1;
    return VSR_IO_OK;
}

/* Builds the result of `load` from `source` in a fresh lease and
 * completes it. The lease takes `slab`: a cold read's, or the copy of a
 * hot result; NONE for an empty one. */
static void load_finish(struct vsr_io_store *store,
                        struct vsr_io_pending_load *load,
                        const struct vsr_io_load_ref *refs,
                        const struct load_source *source, uint32_t slab)
{
    struct vsr_io_replica *replica = store_replica(store);
    uint32_t lease = vsr_io_lease_alloc(replica, slab);
    struct vsr_io_bump *region;
    struct vsr_loaded *loaded;
    int32_t status = VSR_IO_OK;

    STORE_ASSERT(lease != NONE);
    region = &replica->leases[lease].region;
    loaded =
        vsr_io_bump_alloc(region, sizeof(*loaded), alignof(struct vsr_loaded));
    if (loaded == NULL) {
        status = VSR_IO_FAILED;
    } else {
        memset(loaded, 0, sizeof(*loaded));
        loaded->sequence = load->read.sequence;
        if (load->count == 0) {
            loaded->next = load->read.type == VSR_LOAD_LOG ? load->read.end : 0;
        } else if (load->read.type == VSR_LOAD_CLIENT) {
            status =
                build_client(store, load, &refs[0], source, region, loaded);
        } else {
            status = build_entries(store, load, refs, source, region, loaded);
            if (load->read.type == VSR_LOAD_LOG) {
                loaded->next = load->read.first + loaded->count;
            }
        }
    }
    if (status != VSR_IO_OK) {
        vsr_io_lease_release(replica, lease); /* Drops the slab too. */
        complete(store, load->op, status, NONE, NULL);
        return;
    }
    complete(store, load->op, VSR_IO_OK, lease, loaded);
}

/* Answers the queued loads it can, from the head, while leases are free: a read
 * one, a hot one (copied into a FREE slab), an empty one. It passes over the
 * cold ones, which prepare reads in their order, and a hot one that finds no
 * slab: that one stays in the queue and the next poll tries it again
 * (decisions/hot-load-copies). */
static void loads_drain(struct vsr_io_store *store)
{
    struct vsr_io_replica *replica = store_replica(store);
    struct vsr_io_pool *pool = &replica->io->pool;
    uint32_t i = 0;

    while (i < store->loads_count && store->state != VSR_IO_STORE_FAILED &&
           replica->leases_free > 0) {
        struct vsr_io_pending_load *load = loads_at(store, i);
        struct vsr_io_load_ref *refs = load_refs(store, load);
        struct load_source source = {NULL, 0, 0, false};
        uint32_t slab = NONE;

        if (load->state == LOAD_READING) {
            i++;
            continue;
        }
        if (load->state == LOAD_READ) {
            source.base = vsr_io_pool_slab(pool, load->slab);
            source.offset = load->offset;
            source.length = load->got;
            load_finish(store, load, refs, &source, load->slab);
            loads_remove(store, i, false); /* The lease has the slab. */
            continue;
        }
        if (load->count > 0) {
            if (!load_hot(store, load, refs)) {
                i++;
                continue;
            }
            slab = vsr_io_pool_acquire(pool, false);
            if (slab == NONE) {
                i++;
                continue;
            }
            source.base = vsr_io_pool_slab(pool, slab);
            source.hot = true;
            load_copy(store, load, refs, vsr_io_pool_slab(pool, slab),
                      pool->slab_bytes);
        }
        load_finish(store, load, refs, &source, slab);
        loads_remove(store, i, false);
    }
}

/* Makes the progress the held STOREs and queued loads can. A load that ends
 * may have kept the slot a STORE is held for. */
static void ops_drain(struct vsr_io_store *store)
{
    uint32_t loads = store->loads_count;

    stores_drain(store);
    loads_drain(store);
    if (store->loads_count < loads) {
        stores_drain(store);
    }
}

/* True when the log record at the file range [offset, offset + length) is
 * still in the ring and not on media: the file may not hold it yet, a direct
 * read may pass the write in flight, and a failed flush may take from the file
 * what was written. The ring keeps it until then. */
static bool load_unwritten(const struct vsr_io_store *store, uint64_t offset,
                           uint64_t length)
{
    uint64_t ring;

    return extent_locate(store, offset, length, &ring) &&
           ring + length > media_floor(store);
}

/* The block-aligned file range covering the records one read brings in
 * one slab: the batch is cut where the range would exceed the slab or
 * leave the segment, before a record not on media yet, or before one that
 * lies before the first: an APPEND of held entries stored a lower op later
 * (decisions/uncommitted-tail-moves). A base file
 * record's length is not known: the read takes a slab from its offset and
 * is short at the file's end. */
static void load_range(const struct vsr_io_store *store,
                       struct vsr_io_pending_load *load,
                       const struct vsr_io_load_ref *refs, uint64_t slab_bytes)
{
    uint64_t block = block_bytes(store);
    uint64_t begin = refs[0].offset / block * block;
    uint64_t end = begin;
    uint32_t segment = segment_of(store, refs[0].offset);
    uint32_t n = 0;

    if (load->base != 0) {
        load->offset = begin;
        load->length = slab_bytes;
        return;
    }
    for (; n < load->count; ++n) {
        uint64_t record_end = round_up(refs[n].offset + refs[n].length, block);

        if (n > 0 &&
            (segment_of(store, refs[n].offset) != segment ||
             refs[n].offset < begin || record_end - begin > slab_bytes ||
             load_unwritten(store, refs[n].offset, refs[n].length))) {
            break;
        }
        if (record_end > end) {
            end = record_end;
        }
    }
    STORE_ASSERT(n > 0 && end - begin <= slab_bytes);
    load->count = n;
    load->offset = begin;
    load->length = end - begin;
}

/* The load at position `i` ends with `status` in a prepare, after this round's
 * last poll: the next one, which nothing else need bring soon, gives it to the
 * core. The delay keeps a load that the core asks again at once from
 * spinning. */
static void load_refuse(struct vsr_io_store *store, uint32_t i, int32_t status)
{
    struct vsr_io_replica *replica = store_replica(store);

    complete(store, loads_at(store, i)->op, status, NONE, NULL);
    loads_remove(store, i, true);
    vsr_io_deadlines_arm(&replica->io->deadlines, replica->deadline_flush,
                         earlier(replica->io->now + STORE_WAIT_MIN_NS,
                                 vsr_io_store_deadline(store)));
}

/* The position of the first cold load in the queue: one whose read is out or
 * done, or one with a record that is not in the ring. The hot loads ahead of it
 * don't count; loads_count when there is none. */
static uint32_t loads_cold_first(struct vsr_io_store *store)
{
    uint32_t i = 0;

    for (; i < store->loads_count; ++i) {
        struct vsr_io_pending_load *load = loads_at(store, i);

        if (load->state != LOAD_QUEUED ||
            (load->count > 0 &&
             !load_hot(store, load, load_refs(store, load)))) {
            break;
        }
    }
    return i;
}

/* Issues the cold read of the first cold load into a slab, unless the last try
 * failed and its delay still runs. The cold loads are read one at a time, in
 * their order: none while the one ahead is out or waits for a lease. */
static bool prepare_load(struct vsr_io *io, uint32_t replica,
                         struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    struct vsr_io_pending_load *load;
    struct vsr_io_load_ref *refs;
    uint32_t slab;
    uint32_t slot;
    uint32_t i;
    int32_t fd;

    if (store->loads_count == 0 || store->cold_active != 0 ||
        store->waits[VSR_IO_STORE_WAIT_READ].state != WAIT_NONE) {
        return false;
    }
    i = loads_cold_first(store);
    if (i == store->loads_count) {
        return false; /* Answered from poll. */
    }
    load = loads_at(store, i);
    refs = load_refs(store, load);
    if (load->state == LOAD_QUEUED && load->base != 0) {
        /* A base file read resolved when accepted: a PUBLISH or RESTORE
         * packed while it queued may have moved the record, and
         * base_slot names the file of now, so it is resolved again. */
        int32_t status;

        load->count = 0;
        load->base = 0;
        status = resolve_client(store, load, refs);
        if (status != VSR_IO_OK) {
            load_refuse(store, i, status);
            return false;
        }
    }
    if (load->state != LOAD_QUEUED || load->count == 0 ||
        load_hot(store, load, refs)) {
        return false; /* Answered from poll. */
    }
    fd = load->base != 0 ? store->base_slot : store->log_slot;
    if (fd < 0) {
        /* The base's file is closed, or not open yet: the core asks again. */
        STORE_ASSERT(load->base != 0);
        load_refuse(store, i, VSR_IO_RETRY);
        return false;
    }
    if (load->base == 0 &&
        load_unwritten(store, refs[0].offset, refs[0].length)) {
        return false; /* Read once it is on media. */
    }
    slab = vsr_io_pool_acquire(&io->pool, false);
    if (slab == NONE) {
        return false;
    }
    slot = take_slot(io, VSR_IO_SLOT_LOAD, replica, 0, 0);
    if (slot == NONE) {
        vsr_io_pool_release(&io->pool, slab);
        return false;
    }
    load_range(store, load, refs, io->pool.slab_bytes);
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_READ;
    sqe->flags = VSR_IO_SQE_FIXED_FILE | VSR_IO_SQE_FIXED_BUFFER;
    sqe->fd = fd;
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    sqe->buffer_index = (uint16_t)io->pool.region_index;
    sqe->addr = vsr_io_pool_slab(&io->pool, slab);
    sqe->length = (uint32_t)load->length;
    sqe->offset = load->offset;
    load->state = LOAD_READING;
    load->slab = slab;
    load->slot = slot;
    store->cold_active = 1;
    store->cold_slab = slab;
    try_issued(store, &store->load_failed);
    return true;
}

/* The cold read completed: its load decodes once a lease is free. One that
 * failed goes out again after the reads' delay, the load first among the cold
 * ones until then, or fences the store (try_failed).
 * When the store was fenced meanwhile the load is gone and the slab is
 * only now safe to release. */
static void load_done(struct vsr_io_store *store, int32_t result)
{
    struct vsr_io_pending_load *load = NULL;

    store->cold_active = 0;
    for (uint32_t i = 0; i < store->loads_count && load == NULL; ++i) {
        if (loads_at(store, i)->state == LOAD_READING) {
            load = loads_at(store, i);
        }
    }
    if (load == NULL) {
        vsr_io_pool_release(&store_replica(store)->io->pool, store->cold_slab);
        return;
    }
    load->slot = NONE;
    if (result < 0) {
        vsr_io_pool_release(&store_replica(store)->io->pool, load->slab);
        load->slab = NONE;
        load->state = LOAD_QUEUED;
        load->failed = 1;
        try_failed(store, VSR_IO_STORE_WAIT_READ, &store->load_failed, result);
        return;
    }
    read_settled(store);
    load->got = (uint64_t)result;
    load->state = LOAD_READ;
}

int vsr_io_store_load(struct vsr_io_store *store, uint64_t op,
                      const struct vsr_store_read *read)
{
    struct vsr_io_pending_load *load;
    uint32_t refs;
    int32_t status;

    if (store == NULL || op == 0 || read == NULL) {
        return VSR_EINVAL;
    }
    if (store->state == VSR_IO_STORE_FAILED) {
        complete(store, op, VSR_IO_FAILED, NONE, NULL);
        return VSR_OK;
    }
    if ((store->state != VSR_IO_STORE_READY &&
         store->state != VSR_IO_STORE_CREATING) ||
        read->type == VSR_LOAD_RECOVERY || read->type > VSR_LOAD_REQUEST ||
        read->sequence > store->readable || read->sequence < store->reclaim ||
        read->max_count == 0 ||
        store->loads_count == store->limits.operations) {
        return VSR_EINVAL;
    }
    if (read->type == VSR_LOAD_LOG &&
        (read->first > read->end ||
         read->max_count > store->limits.batch_entries)) {
        return VSR_EINVAL;
    }
    load = loads_at(store, store->loads_count);
    store->loads_count++;
    refs = load->refs;
    memset(load, 0, sizeof(*load));
    load->refs = refs;
    load->op = op;
    load->read = *read;
    load->state = LOAD_QUEUED;
    load->slab = NONE;
    load->slot = NONE;
    switch (read->type) {
    case VSR_LOAD_LOG:
        status = resolve_log(store, load, load_refs(store, load));
        break;
    case VSR_LOAD_CLIENT:
        status = resolve_client(store, load, load_refs(store, load));
        break;
    default:
        status = resolve_request(store, load, load_refs(store, load));
        break;
    }
    if (status != VSR_IO_OK) {
        store->loads_count--; /* The newest: dropped from the tail. */
        complete(store, op, status, NONE, NULL);
        return VSR_OK;
    }
    loads_drain(store);
    return VSR_OK;
}

/* -------------------------------------------------------------------------
 * Recovery (store-format.md, "Recovery")
 *
 * An existing log is recovered one executor record at a time: STATX for
 * the size, the superblocks at the file's start, every slot's header, then the
 * records of the start segment and its successors
 * (decisions/recovery-successor-rule) in slab-sized chunks replayed through
 * index_apply, the application's image of the anchor (image_wanted), its
 * clients file through the snapshot module (base_wanted), a flush, the
 * superblock naming run + 1 and the floor, a flush of it, the strays' unlinks
 * (store-open.md, "Strays"), the directory's flush, and the RECOVERY load's
 * completion. The scan judges every range twice before ending at it: a bad
 * range is read once more, and a scan that ends below the durable floor F is
 * damage (decisions/durable-floor). Writing resumes at the block after the last
 * valid record, in the segment holding it: no block below the recovered prefix
 * is ever rewritten.
 * ---------------------------------------------------------------------- */

static bool prepare_superblock(struct vsr_io *io, uint32_t replica,
                               struct vsr_io_store *store,
                               struct vsr_io_sqe *sqe);

/* Deep copies of the logical state into a region: the recovered row must
 * stay valid under its lease while later records replace the store's
 * copies, and the start header's state moves from scratch into the state
 * copies. NULL when the region is exhausted (impossible when sized). */
static const struct vsr_membership *
copy_membership(struct vsr_io_bump *region, const struct vsr_membership *in)
{
    struct vsr_membership *out;
    struct vsr_member *members = NULL;

    if (in == NULL) {
        return NULL;
    }
    out =
        vsr_io_bump_alloc(region, sizeof(*out), alignof(struct vsr_membership));
    if (out == NULL) {
        return NULL;
    }
    *out = *in;
    if (in->count > 0) {
        members = vsr_io_bump_alloc(region, vsr_shape_members_size(in->count),
                                    alignof(struct vsr_member));
        if (members == NULL) {
            return NULL;
        }
        memcpy(members, in->members, vsr_shape_members_size(in->count));
    }
    out->members = members;
    return out;
}

static bool copy_epoch(struct vsr_io_bump *region, const struct vsr_epoch *in,
                       const struct vsr_epoch **out)
{
    struct vsr_epoch *epoch;

    *out = NULL;
    if (in == NULL) {
        return true;
    }
    epoch =
        vsr_io_bump_alloc(region, sizeof(*epoch), alignof(struct vsr_epoch));
    if (epoch == NULL) {
        return false;
    }
    *epoch = *in;
    epoch->current = copy_membership(region, in->current);
    epoch->previous = copy_membership(region, in->previous);
    if ((in->current != NULL && epoch->current == NULL) ||
        (in->previous != NULL && epoch->previous == NULL)) {
        return false;
    }
    *out = epoch;
    return true;
}

static bool copy_hard(struct vsr_io_bump *region,
                      const struct vsr_hard_state *in,
                      struct vsr_hard_state *out)
{
    *out = *in;
    return copy_epoch(region, in->epoch, &out->epoch);
}

/* The manifest bytes are copied too: they come from a record or a header
 * in a slab or the ring, which do not last. */
static bool copy_checkpoint(struct vsr_io_bump *region,
                            const struct vsr_checkpoint *in,
                            struct vsr_checkpoint *out)
{
    *out = *in;
    if (!copy_epoch(region, in->epoch, &out->epoch)) {
        return false;
    }
    out->manifest.spans = NULL;
    out->manifest.count = 0;
    if (in->manifest.size > 0) {
        size_t size = (size_t)in->manifest.size;
        unsigned char *bytes = vsr_io_bump_alloc(region, size, 1);
        struct vsr_span *span =
            vsr_io_bump_alloc(region, sizeof(*span), alignof(struct vsr_span));
        size_t at = 0;

        if (bytes == NULL || span == NULL) {
            return false;
        }
        for (uint32_t i = 0; i < in->manifest.count; ++i) {
            memcpy(bytes + at, in->manifest.spans[i].data,
                   in->manifest.spans[i].size);
            at += in->manifest.spans[i].size;
        }
        span->data = bytes;
        span->size = size;
        out->manifest.spans = span;
        out->manifest.count = 1;
    }
    return true;
}

/* Scratch region for header decoding: the ring, unused until the scan is
 * over. */
static void recovery_scratch(struct vsr_io_store *store,
                             struct vsr_io_bump *region)
{
    vsr_io_bump_init(region, store->ring, (size_t)store->ring_size);
}

static void recovery_release_slab(struct vsr_io_store *store)
{
    if (store->recovery.slab != NONE) {
        vsr_io_pool_release(&store_replica(store)->io->pool,
                            store->recovery.slab);
        store->recovery.slab = NONE;
    }
}

/* Ends the recovery with `status` on the RECOVERY load and fences. A read
 * in flight keeps the slab until its completion. */
static void recovery_fail(struct vsr_io_store *store, int32_t status)
{
    if (store->recovery.io_slot == NONE) {
        recovery_release_slab(store);
    }
    store->recovery.stage = RECOVERY_NONE;
    store_fail(store, status);
}

/* The directory's path, as a record names it. */
static const char *dir_path(const struct vsr_io_store *store)
{
    return store->path != NULL && store->path[0] != '\0' ? store->path : ".";
}

/* A file set aside goes into the pass's count. */
static void listing_count(struct vsr_io_listing *listing, uint64_t suffix)
{
    listing->files++;
    for (uint32_t i = 0; i < VSR_IO_STORE_ASIDE; ++i) {
        if (listing->suffixes[i] == suffix) {
            return;
        }
        if (listing->suffixes[i] == 0) {
            listing->suffixes[i] = suffix;
            return;
        }
    }
}

/* Looks at the entries read: counts the files set aside and returns the name
 * of the next clients file, a fetch's temporary one too with `temporary`, or
 * NULL once it has seen them all. A name that is none of these, or a
 * directory's, is not the store's. */
static const char *listing_clients(struct vsr_io_store *store, bool temporary)
{
    struct vsr_io_listing *listing = &store->listing;

    while (listing->at < listing->filled) {
        const struct vsr_io_dirent *entry =
            (const struct vsr_io_dirent *)(const void *)(store->ring +
                                                         listing->at);
        const size_t log = sizeof(STORE_LOG_NAME) - 1;
        const char *rest = "";
        struct vsr_id id;
        uint64_t suffix;

        listing->at += entry->length;
        listing->position = (uint64_t)entry->position;
        if (entry->type == DT_DIR) {
            continue;
        }
        if (vsr_io_codec_get_clients_name(entry->name, &id, &rest)) {
            if (rest[0] == '\0' ||
                (temporary && strcmp(rest, VSR_IO_TMP_SUFFIX) == 0)) {
                return entry->name;
            }
        } else if (strncmp(entry->name, STORE_LOG_NAME, log) == 0) {
            rest = entry->name + log;
        }
        if (vsr_io_codec_get_aside_suffix(rest, &suffix)) {
            listing_count(listing, suffix);
        }
    }
    return NULL;
}

/* The status takes the files set aside that a whole pass counted. */
static void listing_publish(struct vsr_io_store *store)
{
    const struct vsr_io_listing *listing = &store->listing;

    if (store->aside_files != listing->files ||
        memcmp(store->aside, listing->suffixes, sizeof(store->aside)) != 0) {
        store->aside_files = listing->files;
        memcpy(store->aside, listing->suffixes, sizeof(store->aside));
        store->status_changed = 1;
    }
}

/* The entries read are looked at: whether the listing is over. Renames and
 * unlinks may move positions, so it starts again until a whole pass changed
 * nothing (decisions/directory-listing). */
static bool listing_over(struct vsr_io_store *store)
{
    if (store->listing.changed != 0) {
        listing_start(store);
        return false;
    }
    if (store->listing.filled != 0) {
        return false;
    }
    listing_publish(store);
    return true;
}

/* A creation that started over read entries: it only counts them. The clients
 * files are the replica's own by now, fetched since the core heard NOT_FOUND. */
static void creation_listed(struct vsr_io_store *store)
{
    while (listing_clients(store, false) != NULL) {
    }
    if (listing_over(store)) {
        store->creation = CREATION_WRITE;
    }
}

/* Forgets all that was read of a log, which a new one then starts without. */
static void log_forget(struct vsr_io_store *store)
{
    uint64_t load_op = store->recovery.load_op;

    creation_empty(store);
    memset(&store->recovery, 0, sizeof(store->recovery));
    store->recovery.slab = NONE;
    store->recovery.io_slot = NONE;
    store->recovery.load_op = load_op;
    store->run = 1;
    memset(&store->identity, 0, sizeof(store->identity));
    store->identity_set = false;
    memset(&store->hard, 0, sizeof(store->hard));
    memset(&store->anchor, 0, sizeof(store->anchor));
    store->log_begin = 0;
    store->log_end = 0;
    store->retained_begin = 0;
    store->again_end = 0;
    store->readable = 0;
    store->written = 0;
    store->durable = 0;
    store->flushed = 0;
    store->reclaim = 0;
    store->reclaimed = 0;
    store->client_base = 0;
    store->client_base_floor = 0;
    store->client_base_pending = 0;
    memset(&store->client_base_id, 0, sizeof(store->client_base_id));
    store->clients_sequence = 0;
    store->results_through = 0;
    store->reindexed = 0;
    store->restored = 0;
    store->base_state = BASE_NONE;
    store->image_state = IMAGE_NONE;
    store->image_status = VSR_IO_OK;
    memset(&store->image_id, 0, sizeof(store->image_id));
    memset(&store->image_task, 0, sizeof(store->image_task));
    store->start_slot = 0;
    store->superblock_next = 0;
    store->superblock_floor = 0;
    store->superblock_dirty = 0;
    for (uint32_t i = 0; i < store->options.max_segments; ++i) {
        memset(&store->segments[i], 0, sizeof(store->segments[i]));
        store->segments[i].header_write = NONE;
    }
    memset(store->ops, 0, store->options.max_entries * sizeof(store->ops[0]));
    store->versions_count = 0;
    store->trims_head = 0;
    store->trims_count = 0;
    memset(store->clients, 0,
           store->clients_capacity * sizeof(store->clients[0]));
    store->clients_count = 0;
    store->clients_completed = 0;
}

/* RECOVER of a damaged log, or of none: the clients files of the directory,
 * then the log, go out of the way (store-open.md, "Setting a log aside"). */
static void aside_start(struct vsr_io_store *store)
{
    store->state = VSR_IO_STORE_SETTING_ASIDE;
    store->aside_stage = ASIDE_LIST;
    listing_start(store);
}

static void damaged_set(struct vsr_io_store *store,
                        enum vsr_io_store_damage damage)
{
    if (store->damaged != (uint32_t)damage) {
        store->damaged = damage;
        store->status_changed = 1;
    }
}

/* What the open read can't be recovered whole: every verdict of damage ends
 * here (store-open.md, "Damage"), before anything was written. NEW and JOIN
 * end CORRUPT with each file where it was; RECOVER sets the log aside. */
static void recovery_damaged(struct vsr_io_store *store,
                             enum vsr_io_store_damage damage)
{
    STORE_ASSERT(store->state == VSR_IO_STORE_RECOVERING &&
                 store->recovery.io_slot == NONE && store->error == 0);
    damaged_set(store, damage);
    if (store->start_mode != VSR_START_RECOVER) {
        recovery_fail(store, VSR_IO_CORRUPT);
        return;
    }
    recovery_release_slab(store);
    wait_clear(store, VSR_IO_STORE_WAIT_OPEN);
    log_forget(store);
    aside_start(store);
}

/* Ends the recovery with the status of a step, CORRUPT being damage. */
static void recovery_end(struct vsr_io_store *store, int32_t status,
                         enum vsr_io_store_damage damage)
{
    if (status == VSR_IO_CORRUPT) {
        recovery_damaged(store, damage);
    } else {
        recovery_fail(store, status);
    }
}

/* The paths of the rename that sets `name` aside. False when they don't fit:
 * the open has failed then, with nothing moved, as the clients files come
 * first and have the longest names. */
static bool aside_names(struct vsr_io_store *store, const char *name)
{
    char suffix[VSR_IO_ASIDE_SUFFIX_BYTES];

    while (store->aside_suffix == 0) {
        vsr_io_engine_random(store_replica(store)->io, &store->aside_suffix,
                             sizeof(store->aside_suffix));
    }
    vsr_io_codec_aside_suffix(store->aside_suffix, suffix);
    if (file_path(store->aside_from, store->path, name, "") == NULL ||
        file_path(store->aside_to, store->path, name, suffix) == NULL) {
        store->error = -ENAMETOOLONG;
        recovery_fail(store, VSR_IO_FAILED);
        return false;
    }
    return true;
}

/* Nothing is left under a name that the library reads, and that is on media:
 * to the core the disk is lost. The log is created behind its back, and the
 * STOREs of a warm-up are held until then (decisions/recover-missing-log). */
static void aside_done(struct vsr_io_store *store)
{
    creation_begin(store, CREATION_WRITE);
    complete(store, store->recovery.load_op, VSR_IO_NOT_FOUND, NONE, NULL);
    store->recovery.load_op = 0;
}

/* The entries read are looked at up to the next clients file, which is
 * renamed. */
static void aside_scan(struct vsr_io_store *store)
{
    const char *name = listing_clients(store, false);

    if (name != NULL) {
        if (aside_names(store, name)) {
            store->listing.changed = 1;
            store->aside_stage = ASIDE_CLIENTS;
        }
        return;
    }
    store->aside_stage = ASIDE_LIST;
    if (!listing_over(store)) {
        return;
    }
    if (store->log_slot >= 0) {
        store->aside_stage = ASIDE_CLOSE;
    } else if (store->aside_suffix != 0) {
        store->aside_stage = ASIDE_DIR_SYNC;
    } else {
        aside_done(store);
    }
}

/* The record of the stage succeeded. */
static void aside_advance(struct vsr_io_store *store)
{
    switch ((enum aside_stage)store->aside_stage) {
    case ASIDE_CLIENTS:
        if (store->damaged == VSR_IO_STORE_NOT_DAMAGED) {
            damaged_set(store, VSR_IO_STORE_DAMAGED_LOG); /* A missing one. */
        }
        aside_scan(store);
        return;
    case ASIDE_CLOSE:
        store->log_slot = -1;
        if (aside_names(store, STORE_LOG_NAME)) {
            store->aside_stage = ASIDE_LOG;
        }
        return;
    case ASIDE_LOG:
        listing_count(&store->listing, store->aside_suffix);
        listing_publish(store);
        store->aside_stage = ASIDE_DIR_SYNC;
        return;
    case ASIDE_DIR_SYNC:
        aside_done(store);
        return;
    case ASIDE_LIST:
    default:
        aside_scan(store);
        return;
    }
}

/* Ends the recovery as a refusal (store-open.md, "Refusals"). */
static void recovery_refuse(struct vsr_io_store *store, uint32_t refusal)
{
    recovery_fail(store, vsr_io_store_refuse(store, refusal));
}

/* NEW and JOIN read entries of the directory, with an empty log in it or none:
 * a clients file or one set aside says that a replica ran there
 * (decisions/stray-store-files). The pass goes to its end, so that the status
 * has the files set aside. */
static void recovery_used(struct vsr_io_store *store)
{
    struct vsr_io_listing *listing = &store->listing;

    while (listing_clients(store, false) != NULL) {
        listing->clients = 1;
    }
    if (!listing_over(store)) {
        return;
    }
    if (listing->clients != 0 || listing->files != 0) {
        recovery_refuse(store, VSR_IO_STORE_REFUSED_USED);
    } else if (store->log_slot >= 0) {
        store->recovery.stage = RECOVERY_FLUSH;
    } else {
        store->recovery.stage = RECOVERY_NONE;
        creation_begin(store, CREATION_WRITE);
    }
}

/* Whether the recovered checkpoint has a clients file that the replica uses:
 * a WITNESS has none. */
static bool recovery_has_base(const struct vsr_io_store *store)
{
    return store->recovery.sequence > 0 &&
           store->hard.role == VSR_MEMBER_FULL && !id_zero(store->anchor.id);
}

/* The entries read are looked at up to the next stray, a clients file that the
 * recovered checkpoint doesn't name or a fetch's temporary one, which is
 * unlinked. The recovered prefix is on media by now, so no later recovery goes
 * back to a checkpoint that names another file (decisions/stray-store-files).
 */
static void recovery_strays(struct vsr_io_store *store)
{
    char kept[VSR_IO_CLIENTS_NAME_BYTES] = "";
    const char *name;

    if (recovery_has_base(store)) {
        vsr_io_codec_clients_name(store->anchor.id, kept);
    }
    while ((name = listing_clients(store, true)) != NULL) {
        if (strcmp(name, kept) != 0 &&
            file_path(store->aside_from, store->path, name, "") != NULL) {
            store->recovery.stage = RECOVERY_UNLINK;
            return;
        }
    }
    store->recovery.stage =
        listing_over(store) ? RECOVERY_DIR_SYNC : RECOVERY_STRAYS;
}

/* Bytes of the first read, whole configured blocks: enough to find copy B of
 * a block size the store was not given, within the file and the ring. */
static uint64_t probe_bytes(const struct vsr_io_store *store)
{
    uint64_t bytes = STORE_SUPERBLOCKS * block_bytes(store);

    if (bytes < STORE_PROBE_BYTES) {
        bytes = STORE_PROBE_BYTES;
    }
    if (bytes > store->file_size) {
        bytes = store->file_size;
    }
    if (bytes > store->ring_size) {
        bytes = store->ring_size;
    }
    return bytes - bytes % block_bytes(store);
}

static bool superblock_at(const struct vsr_io_store *store, uint64_t offset,
                          struct vsr_io_wire_superblock *out)
{
    uint64_t bytes = probe_bytes(store);

    return offset < bytes &&
           vsr_io_codec_get_superblock(store->ring + offset,
                                       (size_t)(bytes - offset), out) == VSR_OK;
}

/* The newer valid superblock of the bytes read: copy A at 0, copy B at the
 * configured block size, and when neither is valid copy B at the block size it
 * names itself. */
static bool superblock_find(const struct vsr_io_store *store,
                            struct vsr_io_wire_superblock *out, uint32_t *copy)
{
    struct vsr_io_wire_superblock b;
    bool found = superblock_at(store, 0, out);

    *copy = 0;
    if (superblock_at(store, block_bytes(store), &b) &&
        (!found || b.revision > out->revision)) {
        *out = b;
        *copy = 1;
        found = true;
    }
    for (uint64_t at = STORE_BLOCK_MIN; !found && at < probe_bytes(store);
         at *= 2) {
        found = superblock_at(store, at, out) && out->block_bytes == at;
    }
    return found;
}

static bool superblock_identity(const struct vsr_io_wire_superblock *superblock,
                                struct vsr_store_identity *out)
{
    memset(out, 0, sizeof(*out));
    out->cluster.hi = superblock->cluster_hi;
    out->cluster.lo = superblock->cluster_lo;
    out->replica = superblock->replica;
    out->durability = superblock->durability;
    return !id_zero(out->cluster) || out->replica != 0;
}

/* The first option the superblock was not written under. The identity counts
 * once the superblock carries one. */
static uint32_t superblock_refusal(const struct vsr_io_store *store,
                                   const struct vsr_io_wire_superblock *in)
{
    struct vsr_store_identity identity;
    uint32_t refusal = VSR_IO_STORE_NOT_REFUSED;

    if (in->format != VSR_IO_STORE_FORMAT) {
        return VSR_IO_STORE_REFUSED_FORMAT;
    }
    if (superblock_identity(in, &identity)) {
        refusal = identity_refusal(store, &identity);
    }
    if (refusal != VSR_IO_STORE_NOT_REFUSED) {
        return refusal;
    }
    if (in->block_bytes != store->options.block_bytes) {
        return VSR_IO_STORE_REFUSED_BLOCK_BYTES;
    }
    if (in->segment_bytes != store->options.segment_bytes) {
        return VSR_IO_STORE_REFUSED_SEGMENT_BYTES;
    }
    if (in->header_blocks != store->header_blocks) {
        return VSR_IO_STORE_REFUSED_HEADER_BLOCKS;
    }
    return in->slots > store->options.max_segments ||
                   file_slots(store) > store->options.max_segments
               ? VSR_IO_STORE_REFUSED_MAX_SEGMENTS
               : VSR_IO_STORE_NOT_REFUSED;
}

/* Step 2: the newer valid superblock, the options it was written under and
 * the file size. */
static void recovery_superblocks(struct vsr_io_store *store)
{
    struct vsr_io_recovery *r = &store->recovery;
    struct vsr_io_wire_superblock superblock;
    struct vsr_store_identity identity;
    uint32_t refusal;
    uint32_t chosen;
    uint32_t slots;

    if (!superblock_find(store, &superblock, &chosen)) {
        recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
        return;
    }
    refusal = superblock_refusal(store, &superblock);
    if (refusal != VSR_IO_STORE_NOT_REFUSED) {
        recovery_refuse(store, refusal);
        return;
    }
    slots = file_slots(store);
    if (superblock.start_segment == 0 || superblock.generation == 0 ||
        superblock.slots == 0 || slots < superblock.slots ||
        superblock.start_slot >= slots) {
        recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
        return;
    }
    r->named = superblock_identity(&superblock, &identity) ? 1 : 0;
    r->durable_floor = superblock.durable_floor;
    store->generation = superblock.generation;
    store->superblock_revision = superblock.revision;
    store->superblock_next = (chosen + 1) % STORE_SUPERBLOCKS;
    store->superblock_floor = superblock.durable_floor;
    store->start_segment = superblock.start_segment;
    store->start_slot = superblock.start_slot;
    store->slots = slots; /* The file's, which a crashed growth may have
                             made larger than the superblock's. */
    store->run = superblock.run + 1;
    r->slot = 0;
    r->stage = RECOVERY_HEADERS;
}

/* Step 4: the start segment's state into the store. */
static int32_t recovery_install(struct vsr_io_store *store,
                                const struct vsr_io_wire_segment *fixed,
                                const struct vsr_store_identity *identity,
                                const struct vsr_hard_state *hard,
                                const struct vsr_checkpoint *checkpoint)
{
    struct vsr_io_recovery *r = &store->recovery;
    struct vsr_io_bump hard_region;
    struct vsr_io_bump anchor_region;
    bool state = (fixed->flags & VSR_IO_SEGMENT_STATE) != 0;

    if (state && (!vsr_hard_restart_fields_valid(hard) ||
                  !vsr_hard_restart_report_valid(
                      hard, fixed->log_end != 0 ? fixed->log_end : 1))) {
        return VSR_IO_CORRUPT;
    }
    state_regions(store, &hard_region, &anchor_region);
    memset(&store->hard, 0, sizeof(store->hard));
    memset(&store->anchor, 0, sizeof(store->anchor));
    store->identity_set = state;
    if (state) {
        store->identity = *identity;
        if (!copy_hard(&hard_region, hard, &store->hard)) {
            return VSR_IO_FAILED;
        }
    }
    if (checkpoint != NULL &&
        !copy_checkpoint(&anchor_region, checkpoint, &store->anchor)) {
        return VSR_IO_FAILED;
    }
    store->log_begin = fixed->log_begin;
    store->log_end = fixed->log_end;
    store->retained_begin = fixed->log_begin;
    store->client_base = fixed->client_base;
    store->client_base_id = store->anchor.id;
    store->results_through = store->anchor.op;
    r->sequence = fixed->last_sequence;
    r->run = fixed->run;
    r->record_run = fixed->run;
    r->last_slot = store->start_slot;
    r->resume = slot_offset(store, store->start_slot) + store->header_bytes;
    return VSR_IO_OK;
}

/* Step 3: one slot's header; a valid one is a candidate segment, the
 * start slot must hold the start segment. One above the limits is a refusal
 * in any slot but a freed one, whose segment is older than the start, so every
 * header is read before a bad start slot is judged. */
static void recovery_header(struct vsr_io_store *store)
{
    struct vsr_io_recovery *r = &store->recovery;
    struct vsr_io_segment *segment = &store->segments[r->slot];
    struct vsr_io_wire_segment fixed;
    struct vsr_store_identity identity;
    struct vsr_hard_state hard;
    struct vsr_checkpoint *checkpoint = NULL;
    struct vsr_io_bump scratch;
    bool valid;
    int rc;

    recovery_scratch(store, &scratch);
    memset(segment, 0, sizeof(*segment));
    segment->header_write = NONE;
    rc = vsr_io_codec_get_segment(
        vsr_io_pool_slab(&store_replica(store)->io->pool, r->slab),
        (size_t)store->header_bytes, &store->limits, &scratch, &fixed,
        &identity, &hard, &checkpoint);
    valid = (rc == VSR_OK || rc == VSR_ELIMIT) &&
            fixed.generation == store->generation && fixed.segment != 0;
    if (valid && rc == VSR_ELIMIT && fixed.segment >= store->start_segment) {
        recovery_refuse(store, VSR_IO_STORE_REFUSED_LIMITS);
        return;
    }
    if (valid) {
        segment->number = fixed.segment;
        segment->first_sequence = fixed.last_sequence + 1;
        segment->last_sequence = fixed.last_sequence;
        segment->used = store->header_bytes;
        segment->run = fixed.run;
        segment->phase = VSR_IO_SEGMENT_FREE; /* A candidate until visited. */
        if (fixed.durable_floor > r->durable_floor) {
            r->durable_floor = fixed.durable_floor;
        }
        if (fixed.segment >= store->next_segment) {
            store->next_segment = fixed.segment + 1;
        }
    }
    if (r->slot == store->start_slot && valid &&
        fixed.segment == store->start_segment) {
        uint32_t refusal = VSR_IO_STORE_NOT_REFUSED;
        int32_t status;

        if (r->named == 0 && (fixed.flags & VSR_IO_SEGMENT_STATE) != 0) {
            refusal = identity_refusal(store, &identity);
        }
        if (refusal == VSR_IO_STORE_NOT_REFUSED && fixed.last_sequence > 0 &&
            store->start_mode != VSR_START_RECOVER) {
            refusal = VSR_IO_STORE_REFUSED_USED;
        }
        if (refusal != VSR_IO_STORE_NOT_REFUSED) {
            recovery_refuse(store, refusal);
            return;
        }
        status = recovery_install(store, &fixed, &identity, &hard, checkpoint);
        if (status == VSR_IO_OK) {
            r->started = 1;
        } else if (status != VSR_IO_CORRUPT) {
            recovery_fail(store, status);
            return;
        }
        /* An unusable start header is damage, after checking the other
         * headers for refusals as with an unreadable start slot. */
    }
    r->slot++;
    r->retried = 0;
    if (r->slot == store->slots) {
        if (r->started == 0) {
            recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
            return;
        }
        /* Step 5 starts in the start segment. */
        r->slot = store->start_slot;
        store->segments[r->slot].phase = VSR_IO_SEGMENT_SEALED;
        r->mode = SCAN_CHAIN;
        r->chain_resume = 0;
        r->offset = slot_offset(store, r->slot) + store->header_bytes;
        r->position = r->offset;
        r->stage = RECOVERY_SCAN;
    }
}

/* The op of the newest completed record of the client table, 0 when there is
 * none. A CLIENTS change above the base is kept until a later base covers it
 * (decisions/freeing-floor), so the table holds all the records up to it. A
 * witness keeps no table: what it has left over from a full member's is of no
 * use. */
static uint64_t clients_through(const struct vsr_io_store *store)
{
    uint64_t op = 0;

    if (store->hard.role != VSR_MEMBER_FULL) {
        return 0;
    }
    for (uint32_t i = 0; i < store->clients_capacity; ++i) {
        const struct vsr_io_client *entry = &store->clients[i];

        if (entry->current.number != 0 && entry->current.op > op) {
            op = entry->current.op;
        }
    }
    return op;
}

/* The recovered row over the store's own copies of the state. */
static void recovery_row(const struct vsr_io_store *store,
                         struct vsr_recovered *row)
{
    memset(row, 0, sizeof(*row));
    row->identity = store->identity;
    row->sequence = store->recovery.sequence;
    /* No change has named an op yet (log_start): the log of a genesis
     * is empty at op 1 (vsr.h). */
    row->log_begin = store->log_begin != 0 ? store->log_begin : 1;
    row->log_end = store->log_end != 0 ? store->log_end : 1;
    row->hard = store->hard;
    row->checkpoint = id_zero(store->anchor.id) ? NULL : &store->anchor;
    row->clients_through = clients_through(store);
}

/* Whether the core can start from what was replayed, the identity and the
 * hard state of transaction 1 included: false when the recovery was ended
 * instead. */
static bool recovery_accepts(struct vsr_io_store *store)
{
    struct vsr_validation validation = {.limits = &store->limits};
    struct vsr_recovered row;
    int rc;

    recovery_row(store, &row);
    rc = vsr_validate_recovered(&validation, &row);
    if (rc == VSR_OK && validation.failure_code == VSR_FAILURE_NONE) {
        return true;
    }
    recovery_end(store,
                 rc == VSR_OK ? VSR_IO_CORRUPT : decode_failure(store, rc),
                 VSR_IO_STORE_DAMAGED_LOG);
    return false;
}

/* The snapshot module loads the anchor's file. */
static void recovery_base(struct vsr_io_store *store)
{
    store->base_state = BASE_WANTED;
    store->base_kind = BASE_RECOVERY;
    store->base_op = 0;
    store->base_id = store->anchor.id;
    store->base_sequence = store->client_base;
    store->recovery.stage = RECOVERY_BASE;
}

/* The task is the one the core issues first for this row
 * (vsr_checkpoint_recover). */
static void recovery_image(struct vsr_io_store *store)
{
    memset(&store->image_task, 0, sizeof(store->image_task));
    store->image_task.op = store->anchor.op;
    store->image_task.sequence = store->recovery.sequence;
    store->image_task.checkpoint = &store->anchor;
    store->image_id = store->anchor.id;
    store->image_state = IMAGE_WANTED;
    store->recovery.stage = RECOVERY_IMAGE;
}

/* Step 8's state: the log resumes after the valid prefix. */
static void recovery_scan_end(struct vsr_io_store *store)
{
    struct vsr_io_recovery *r = &store->recovery;

    recovery_release_slab(store);
    if (store->log_end > store->log_begin &&
        store->log_end - store->log_begin > store->options.max_entries) {
        recovery_refuse(store, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
        return;
    }
    if (r->sequence > 0 && !recovery_accepts(store)) {
        return;
    }
    if (r->sequence < r->durable_floor) {
        /* decisions/durable-floor. */
        recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
        return;
    }
    /* The superblock, once it carries an identity, names the replica's, which
     * the log's then is too. */
    if (r->sequence > 0 &&
        identity_refusal(store, &store->identity) != VSR_IO_STORE_NOT_REFUSED) {
        recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
        return;
    }
    /* Every op of the recovered log was replayed: the start segment's
     * header names the log as of its first record, whose earlier ops the
     * freed segments held, and freeing kept every revision from the
     * sequence on media on (decisions/freeing-floor). A row older than that
     * (media corruption of flushed records the floor does not cover) lacks ops
     * and is damage rather than served with holes
     * (decisions/durable-floor). */
    for (uint64_t op = store->log_begin; op < store->log_end; ++op) {
        if (op_current(store, op) == NULL) {
            recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
            return;
        }
    }
    /* Ops filled in out of order: the clients' retained entries as if the
     * entries had been read in order (decisions/uncommitted-tail-moves). */
    if (r->refilled != 0) {
        int32_t status = retained_rebuild(store);

        if (status != VSR_IO_OK) {
            recovery_fail(store, status);
            return;
        }
    }
    /* Stale headers (never visited) and abandoned successors (visited
     * after the last record, so still naming it) free their slots
     * (decisions/recovery-successor-rule); the rest of the chain is SEALED but
     * for the segment holding the last record, which is OPEN at the block after
     * it. */
    for (uint32_t slot = 0; slot < store->slots; ++slot) {
        struct vsr_io_segment *segment = &store->segments[slot];

        if (segment->number != 0 && slot != r->last_slot &&
            (segment->phase == VSR_IO_SEGMENT_FREE ||
             segment->last_sequence >= r->sequence)) {
            memset(segment, 0, sizeof(*segment));
            segment->header_write = NONE;
        }
    }
    store->segments[r->last_slot].phase = VSR_IO_SEGMENT_OPEN;
    store->segments[r->last_slot].last_sequence = r->sequence;
    store->segments[r->last_slot].used =
        r->resume - slot_offset(store, r->last_slot);
    store->current = r->last_slot;
    store->readable = r->sequence;
    store->written = r->sequence;
    store->flushed = r->sequence;
    store->durable = r->sequence;
    store->reclaim = 0;
    store->reclaimed = 0;
    store->client_base_floor = store->client_base;
    store->client_base_pending = 0;
    store->packed_since_durable = 0;
    store->head = 0;
    store->issued = 0;
    store->retained_floor = 0;
    store->file_head = r->resume;
    extent_begin(store, r->last_slot, 0);
    if (recovery_has_base(store)) {
        /* Step 8: the two halves of the anchor's snapshot. A record is
         * recovered under RECOVER only, and a RETIRED replica has no use for
         * the application's. */
        if (store->hard.state != VSR_HARD_RETIRED) {
            recovery_image(store);
        } else {
            recovery_base(store);
        }
        return;
    }
    if (store->start_mode != VSR_START_RECOVER) {
        r->stage = RECOVERY_USED; /* A log without a record. */
        listing_start(store);
        return;
    }
    r->stage = RECOVERY_FLUSH;
}

static void recovery_scan_end(struct vsr_io_store *store);

/* The sweep of the slots the chain never visited (decisions/durable-floor), or
 * the end of the scan once every slot was seen. */
static void recovery_rest(struct vsr_io_store *store)
{
    struct vsr_io_recovery *r = &store->recovery;
    uint32_t slot = r->mode == SCAN_REST ? r->slot + 1 : 0;

    while (slot < store->slots &&
           store->segments[slot].phase == VSR_IO_SEGMENT_SEALED) {
        slot++; /* Visited: its records were counted or swept. */
    }
    if (slot == store->slots) {
        recovery_scan_end(store);
        return;
    }
    r->mode = SCAN_REST;
    r->chain_resume = 0;
    r->slot = slot;
    r->offset = slot_offset(store, slot) + store->header_bytes;
    r->position = r->offset;
    r->retried = 0;
}

/* Step 6: the scan of the current segment ended at `sequence`; the
 * successor is the candidate naming it with the greatest number and a
 * run at or above the current one, else the chain is over. */
static void recovery_successor(struct vsr_io_store *store)
{
    struct vsr_io_recovery *r = &store->recovery;
    uint32_t best = NONE;

    for (uint32_t slot = 0; slot < store->slots; ++slot) {
        const struct vsr_io_segment *segment = &store->segments[slot];

        if (segment->number != 0 && segment->phase == VSR_IO_SEGMENT_FREE &&
            segment->last_sequence == r->sequence && segment->run >= r->run &&
            (best == NONE || segment->number > store->segments[best].number)) {
            best = slot;
        }
    }
    if (best == NONE) {
        recovery_rest(store);
        return;
    }
    store->segments[best].phase = VSR_IO_SEGMENT_SEALED;
    if (store->segments[best].run > r->run) {
        r->run = store->segments[best].run;
    }
    r->mode = SCAN_CHAIN;
    r->chain_resume = 0;
    r->slot = best;
    r->offset = slot_offset(store, best) + store->header_bytes;
    r->position = r->offset;
    r->retried = 0;
}

/* A range at `at` that reads bad or foreign while replaying: read
 * once more before it is judged (true: a re-read is due); the second
 * verdict ends the chain in this slot, which is swept from `at` on. A
 * verdict inside a block ends only that block: the bytes after the last
 * valid record of a block are dead once writing resumed at the block
 * after it (decisions/recovery-flush-and-resume), so the chain resumes there
 * once the dead tail is swept (decisions/recovery-flush-and-resume). */
static bool recovery_judge(struct vsr_io_store *store, uint64_t at)
{
    struct vsr_io_recovery *r = &store->recovery;
    uint64_t block = block_bytes(store);

    if (r->mode != SCAN_CHAIN) {
        return false;
    }
    if (r->retried == 0 || r->retry_offset != at) {
        r->retried = 1;
        r->retry_offset = at;
        r->offset = at / block * block;
        r->position = at;
        return true;
    }
    r->mode = SCAN_SWEEP;
    r->chain_resume = at % block != 0 ? round_up(at, block) : 0;
    return false;
}

/* The slot's data is exhausted. */
static void recovery_exhausted(struct vsr_io_store *store)
{
    if (store->recovery.mode == SCAN_REST) {
        recovery_rest(store);
    } else {
        recovery_successor(store);
    }
}

/* Whether the chain takes the record: the next sequence, and not the first
 * record of a later run behind a record that run's recovery did not recover: a
 * run begins at a recovery, which made what it recovered durable, so its
 * records carry flushed >= that sequence; an older run's record the torn
 * rewrite of a block left before it is not its predecessor
 * (decisions/log-format). */
static bool record_next(const struct vsr_io_recovery *r,
                        const struct vsr_io_wire_record *header)
{
    return header->sequence == r->sequence + 1 && header->run >= r->run &&
           (header->run <= r->record_run || header->flushed >= r->sequence);
}

/* Step 5: judges and replays the records of the chunk in the slab, or
 * sweeps it for floors. */
static void recovery_chunk(struct vsr_io_store *store, uint64_t chunk)
{
    struct vsr_io_recovery *r = &store->recovery;
    const unsigned char *base =
        vsr_io_pool_slab(&store_replica(store)->io->pool, r->slab);
    uint64_t block = block_bytes(store);
    uint64_t data_end =
        slot_offset(store, r->slot) + store->options.segment_bytes;

    for (;;) {
        struct vsr_io_cursor cursor;
        struct vsr_io_wire_record header;
        uint64_t at;
        uint64_t p;
        uint64_t remaining;
        uint64_t skip = VSR_IO_WIRE_ALIGN;
        bool more;
        bool valid = false;
        uint32_t kind = 0;
        int32_t status;
        int rc;

        if (r->mode == SCAN_SWEEP && r->chain_resume != 0 &&
            r->position >= r->chain_resume) {
            /* The dead tail is swept (a stale record straddling its end
             * counted; its remainder is no header): the chain resumes
             * at the block after it (decisions/recovery-flush-and-resume). */
            r->position = r->chain_resume;
            r->chain_resume = 0;
            r->mode = SCAN_CHAIN;
            r->retried = 0;
        }
        at = r->position;
        p = at - r->offset;
        remaining = p < chunk ? chunk - p : 0;
        /* A record straddling the chunk's end is read again from its
         * block, when that makes progress and the segment has the
         * bytes (SCAN_END covers a short header too). */
        more = r->offset + chunk < data_end && at / block * block > r->offset;
        if (at >= data_end) {
            recovery_exhausted(store);
            return;
        }
        if (remaining < sizeof(header) && more) {
            r->offset = at / block * block;
            r->position = at;
            return;
        }
        STORE_ASSERT(remaining > 0); /* The chunk was read whole. */
        vsr_io_cursor_init_one(&cursor, base + p, (size_t)remaining);
        rc = vsr_io_codec_get_record(&cursor, store->max_record_bytes, &header,
                                     &kind);
        if (rc == VSR_ELIMIT && header.generation == store->generation) {
            /* Above the record limit: its header alone counts. */
            if (r->mode == SCAN_CHAIN && record_next(r, &header)) {
                recovery_refuse(store, VSR_IO_STORE_REFUSED_LIMITS);
                return;
            }
            if (header.flushed > r->durable_floor) {
                r->durable_floor = header.flushed;
            }
            skip = sizeof(header);
        }
        if (rc == VSR_OK) {
            if (kind == VSR_IO_SCAN_PAD) {
                /* A PAD's length is not CRC-covered: it runs exactly to
                 * the block's end. */
                valid = header.length == block - at % block &&
                        header.length <= remaining;
            } else if (kind == VSR_IO_SCAN_RECORD) {
                if (header.length > remaining) {
                    if (more) {
                        r->offset = at / block * block;
                        r->position = at;
                        return;
                    }
                } else {
                    valid = vsr_io_codec_check_record(&cursor, &header) &&
                            header.generation == store->generation;
                }
            }
        }
        if (valid && kind == VSR_IO_SCAN_RECORD &&
            header.flushed > r->durable_floor) {
            r->durable_floor = header.flushed; /* decisions/durable-floor. */
        }
        if (valid && kind == VSR_IO_SCAN_RECORD && r->mode == SCAN_CHAIN &&
            !record_next(r, &header)) {
            valid = false; /* Stale or torn. */
        }
        if (!valid) {
            if (recovery_judge(store, at)) {
                return;
            }
            /* Sweeping: PAD and record headers are tried at every
             * aligned position, so a record behind a bad range counts. */
            r->position = at + skip;
            continue;
        }
        if (kind == VSR_IO_SCAN_PAD) {
            r->position = at + header.length;
            continue;
        }
        if (r->mode == SCAN_CHAIN) {
            if (store->start_mode != VSR_START_RECOVER) {
                /* NEW and JOIN say that the replica never ran. */
                recovery_refuse(store, VSR_IO_STORE_REFUSED_USED);
                return;
            }
            if (!index_apply(store, at, header.length, base + p, &status)) {
                /* Valid bytes, wrong content. */
                recovery_end(store, status, VSR_IO_STORE_DAMAGED_LOG);
                return;
            }
            /* No older revision can be named once recovery ends, so nothing
             * is kept for one: a segment not yet freed may hold any number of
             * truncated or trimmed ops (decisions/truncate-waits-for-versions).
             */
            revisions_reclaim(store, header.sequence);
            r->sequence = header.sequence;
            r->run = header.run;
            r->record_run = header.run;
            r->last_slot = r->slot;
            r->resume = round_up(at + header.length, block);
            store->segments[r->slot].last_sequence = header.sequence;
            store->segments[r->slot].used =
                r->resume - slot_offset(store, r->slot);
        }
        r->position = at + header.length;
    }
}

/* A recovery read completed. The store fenced meanwhile only releases the
 * slab. */
static void recovery_read_done(struct vsr_io_store *store, int32_t result)
{
    struct vsr_io_recovery *r = &store->recovery;

    r->io_slot = NONE;
    if (store->state != VSR_IO_STORE_RECOVERING) {
        recovery_release_slab(store);
        return;
    }
    if (open_waits(store, result)) {
        return; /* The same range again. */
    }
    if (result < 0 && vsr_io_store_fault(result) != VSR_IO_STORE_FAULT_RANGE) {
        store->error = result;
        recovery_fail(store, VSR_IO_FAILED);
        return;
    }
    if (result < 0 || (uint64_t)result < r->expected) {
        /* Damage wherever it lies: it can hide the floor F
         * (decisions/durable-floor). */
        r->range_reads++;
        if (r->range_reads < VSR_IO_STORE_RANGE_READS) {
            vsr_io_store_wait(store, result < 0 ? result : -EIO);
        } else {
            recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
        }
        return;
    }
    r->range_reads = 0;
    vsr_io_store_resumed(store);
    switch (r->stage) {
    case RECOVERY_SUPERBLOCKS:
        recovery_superblocks(store);
        break;
    case RECOVERY_HEADERS:
        recovery_header(store);
        break;
    case RECOVERY_SCAN:
        recovery_chunk(store, (uint64_t)result);
        break;
    default:
        STORE_ASSERT(false);
        break;
    }
}

/* Step 7 ended: the snapshot module loaded the anchor's file, which
 * base_end applied; the retained index is rebuilt over the table. */
static void recovery_base_done(struct vsr_io_store *store, int32_t status)
{
    if (status != VSR_IO_OK) {
        recovery_end(store, status, VSR_IO_STORE_DAMAGED_CLIENTS);
        return;
    }
    status = clients_check(store);
    if (status == VSR_IO_OK) {
        status = retained_rebuild(store);
    }
    if (status != VSR_IO_OK) {
        recovery_fail(store, status);
        return;
    }
    vsr_io_store_resumed(store);
    store->recovery.stage = RECOVERY_FLUSH;
}

/* Step 8: READY, and the RECOVERY load completes with the row (in a
 * lease region) or NOT_FOUND for a log without records
 * (decisions/recover-missing-log). */
static void recovery_finish(struct vsr_io_store *store)
{
    struct vsr_io_recovery *r = &store->recovery;
    struct vsr_io_replica *replica = store_replica(store);
    struct vsr_io_bump *region;
    struct vsr_loaded *loaded = NULL;
    struct vsr_recovered *row = NULL;
    struct vsr_recovered recovered;
    struct vsr_checkpoint *checkpoint = NULL;
    uint32_t lease;
    bool ok;

    r->stage = RECOVERY_NONE;
    ready(store);
    if (r->load_op == 0) {
        return;
    }
    if (r->sequence == 0) {
        complete(store, r->load_op, VSR_IO_NOT_FOUND, NONE, NULL);
        r->load_op = 0;
        return;
    }
    lease = vsr_io_lease_alloc(replica, NONE);
    if (lease == NONE) {
        store_fail(store, VSR_IO_FAILED); /* Every lease is free at open. */
        return;
    }
    region = &replica->leases[lease].region;
    loaded =
        vsr_io_bump_alloc(region, sizeof(*loaded), alignof(struct vsr_loaded));
    row =
        vsr_io_bump_alloc(region, sizeof(*row), alignof(struct vsr_recovered));
    ok = loaded != NULL && row != NULL;
    recovery_row(store, &recovered);
    if (ok) {
        memset(loaded, 0, sizeof(*loaded));
        *row = recovered;
        ok = copy_hard(region, &recovered.hard, &row->hard);
    }
    if (ok && recovered.checkpoint != NULL) {
        checkpoint = vsr_io_bump_alloc(region, sizeof(*checkpoint),
                                       alignof(struct vsr_checkpoint));
        ok = checkpoint != NULL &&
             copy_checkpoint(region, recovered.checkpoint, checkpoint);
        row->checkpoint = checkpoint;
    }
    if (!ok) {
        vsr_io_lease_release(replica, lease);
        store_fail(store, VSR_IO_FAILED); /* Sized by load_region. */
        return;
    }
    loaded->items = row;
    loaded->sequence = r->sequence;
    loaded->count = 1;
    complete(store, r->load_op, VSR_IO_OK, lease, loaded);
    r->load_op = 0;
}

/* Issues one recovery READ of the log. */
static bool recovery_read(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_store *store, struct vsr_io_sqe *sqe,
                          uint64_t offset, uint64_t length, void *addr,
                          uint32_t buffer_index)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_LOAD, replica, RECOVERY_SUB, 0);

    if (slot == NONE) {
        return false;
    }
    log_sqe(store, sqe, VSR_IO_SQE_READ,
            vsr_io_slots_user_data(&io->slots, slot));
    sqe->flags |= VSR_IO_SQE_FIXED_BUFFER;
    sqe->buffer_index = (uint16_t)buffer_index;
    sqe->addr = addr;
    sqe->length = (uint32_t)length;
    sqe->offset = offset;
    store->recovery.io_slot = slot;
    store->recovery.expected = offset >= store->file_size ? 0
                               : store->file_size - offset < length
                                   ? store->file_size - offset
                                   : length;
    return true;
}

/* Issues a recovery read into the slab, taken when needed. */
static bool recovery_read_slab(struct vsr_io *io, uint32_t replica,
                               struct vsr_io_store *store,
                               struct vsr_io_sqe *sqe, uint64_t offset,
                               uint64_t length)
{
    if (store->recovery.slab == NONE) {
        store->recovery.slab = vsr_io_pool_acquire(&io->pool, false);
        if (store->recovery.slab == NONE) {
            return false; /* A slab frees eventually (the reserve). */
        }
    }
    return recovery_read(io, replica, store, sqe, offset, length,
                         vsr_io_pool_slab(&io->pool, store->recovery.slab),
                         io->pool.region_index);
}

/* The flush of a recovery step in FDATASYNC mode; DSYNC needs none. */
static bool recovery_flush(struct vsr_io *io, uint32_t replica,
                           struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_FLUSH, replica, 0, 0);

    if (slot == NONE) {
        return false;
    }
    log_sqe(store, sqe, VSR_IO_SQE_FSYNC,
            vsr_io_slots_user_data(&io->slots, slot));
    sqe->op_flags = VSR_IO_FSYNC_DATASYNC;
    store->flush_slot = slot;
    io->stats.flushes++;
    return true;
}

/* One read of the listing, into the ring. */
static bool prepare_listing(struct vsr_io *io, uint32_t replica,
                            struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_LIST, 0);

    if (slot == NONE) {
        return false;
    }
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_GETDENTS;
    sqe->fd = store->dir_fd;
    sqe->addr = dir_path(store);
    sqe->addr2 = store->ring;
    sqe->length = (uint32_t)(store->ring_size < STORE_LISTING_BYTES
                                 ? store->ring_size
                                 : STORE_LISTING_BYTES);
    sqe->offset = store->listing.position;
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    store->file_op = FILE_LIST;
    return true;
}

/* The UNLINKAT of a stray. */
static bool prepare_unlink(struct vsr_io *io, uint32_t replica,
                           struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_UNLINK, 0);

    if (slot == NONE) {
        return false;
    }
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_UNLINKAT;
    sqe->fd = store->dir_fd;
    sqe->addr = store->aside_from;
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    store->file_op = FILE_UNLINK;
    return true;
}

/* One recovery step: advances through the stages needing no I/O and
 * issues at most one record; false while a completion is awaited. */
static bool prepare_recovery(struct vsr_io *io, uint32_t replica,
                             struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    struct vsr_io_recovery *r = &store->recovery;
    uint64_t chunk;

    for (;;) {
        if (r->io_slot != NONE || store->file_op != FILE_NONE ||
            store->flush_slot != NONE || store->superblock_pending != 0) {
            return false;
        }
        if (store->error != 0) {
            recovery_fail(store, VSR_IO_FAILED); /* A flush or write failed. */
            return false;
        }
        switch (r->stage) {
        case RECOVERY_STAT: {
            uint32_t slot =
                take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_STAT, 0);

            if (slot == NONE) {
                return false;
            }
            memset(sqe, 0, sizeof(*sqe));
            sqe->opcode = VSR_IO_SQE_STATX;
            sqe->fd = store->dir_fd;
            sqe->addr = store->log_path;
            sqe->addr2 = store->ring; /* Scratch for the struct statx. */
            sqe->length = STATX_SIZE;
            sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
            store->file_op = FILE_STAT;
            return true;
        }
        case RECOVERY_SUPERBLOCKS:
            if (probe_bytes(store) == 0) {
                /* Not one block. */
                recovery_damaged(store, VSR_IO_STORE_DAMAGED_LOG);
                return false;
            }
            return recovery_read(io, replica, store, sqe, 0, probe_bytes(store),
                                 store->ring, store->region_index);
        case RECOVERY_HEADERS:
            return recovery_read_slab(io, replica, store, sqe,
                                      slot_offset(store, r->slot),
                                      store->header_bytes);
        case RECOVERY_SCAN:
            chunk =
                io->pool.slab_bytes / block_bytes(store) * block_bytes(store);
            if (chunk > slot_offset(store, r->slot) +
                            store->options.segment_bytes - r->offset) {
                chunk = slot_offset(store, r->slot) +
                        store->options.segment_bytes - r->offset;
            }
            return recovery_read_slab(io, replica, store, sqe, r->offset,
                                      chunk);
        case RECOVERY_IMAGE:
            return false; /* image_done advances. */
        case RECOVERY_BASE:
            return false; /* base_resume advances. */
        case RECOVERY_FLUSH:
        case RECOVERY_FLUSH_AGAIN:
            if (store->options.sync_mode != VSR_IO_SYNC_FDATASYNC) {
                recovery_flushed(store);
                continue;
            }
            return recovery_flush(io, replica, store, sqe);
        case RECOVERY_SUPERBLOCK:
            store->superblock_dirty = 1;
            return prepare_superblock(io, replica, store, sqe);
        case RECOVERY_USED:
        case RECOVERY_STRAYS:
            return prepare_listing(io, replica, store, sqe);
        case RECOVERY_UNLINK:
            return prepare_unlink(io, replica, store, sqe);
        case RECOVERY_DIR_SYNC:
            return prepare_fsync(io, replica, store, sqe, FILE_DIR_SYNC,
                                 (int32_t)store->dir_slot);
        default:
            return false;
        }
    }
}

/* -------------------------------------------------------------------------
 * Open, poll, prepare, complete
 * ---------------------------------------------------------------------- */

void vsr_io_store_open(struct vsr_io_store *store, uint32_t start_mode,
                       const struct vsr_store_identity *expected,
                       uint64_t load_op, const struct vsr_store_read *read)
{
    (void)read;
    if (store == NULL || expected == NULL ||
        store->state != VSR_IO_STORE_CLOSED) {
        return;
    }
    store->start_mode = start_mode;
    store->expected = *expected;
    store->recovery.load_op = load_op;
    store->open_op = load_op;
    store->state = VSR_IO_STORE_OPENING;
    store->run = 1;
}

bool vsr_io_store_image_wanted(const struct vsr_io_store *store)
{
    return store != NULL && store->image_state == IMAGE_WANTED;
}

void vsr_io_store_image_install(struct vsr_io_store *store, struct vsr_op *op)
{
    STORE_ASSERT(store->image_state == IMAGE_WANTED);
    memset(op, 0, sizeof(*op));
    op->type = VSR_OP_SNAPSHOT_INSTALL;
    op->id = store->open_op;
    op->data = &store->image_task;
    store->image_state = IMAGE_OUT;
}

bool vsr_io_store_image_owns(const struct vsr_io_store *store, uint64_t op)
{
    return store != NULL && op != 0 && op == store->open_op;
}

int vsr_io_store_image_done(struct vsr_io_store *store, int32_t status)
{
    if (store == NULL || store->image_state != IMAGE_OUT ||
        status < VSR_IO_OK || status > VSR_IO_REFUSED) {
        return VSR_EINVAL;
    }
    if (status == VSR_IO_CORRUPT || status == VSR_IO_NOT_FOUND) {
        recovery_damaged(store, VSR_IO_STORE_DAMAGED_IMAGE);
        return VSR_OK;
    }
    store->image_status = status;
    store->image_state = IMAGE_ANSWERED;
    recovery_base(store);
    return VSR_OK;
}

bool vsr_io_store_image_answered(struct vsr_io_store *store,
                                 const struct vsr_op *op, int32_t *status)
{
    const struct vsr_snapshot_task *task = op->data;

    if (store->image_state != IMAGE_ANSWERED) {
        return false;
    }
    store->image_state = IMAGE_NONE;
    *status = store->image_status;
    return op->type == VSR_OP_SNAPSHOT_INSTALL && task != NULL &&
           task->checkpoint != NULL &&
           id_equal(task->checkpoint->id, store->image_id);
}

/* An OPENAT of the log, under its name or as log.tmp, into file_slot. */
static bool prepare_openat(struct vsr_io *io, uint32_t replica,
                           struct vsr_io_store *store, struct vsr_io_sqe *sqe,
                           uint32_t op, const char *path, uint32_t flags)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_FILE, replica, op, 0);

    if (slot == NONE) {
        return false;
    }
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_OPENAT;
    sqe->flags = VSR_IO_SQE_DIRECT;
    sqe->fd = store->dir_fd;
    sqe->fd2 = (int32_t)store->file_slot;
    sqe->addr = path;
    sqe->length = (flags & (uint32_t)O_CREAT) != 0 ? STORE_FILE_MODE : 0;
    sqe->op_flags =
        (uint32_t)O_RDWR | flags |
        (store->options.direct_io != 0 ? (uint32_t)O_DIRECT : 0u) |
        (store->options.sync_mode == VSR_IO_SYNC_DSYNC ? (uint32_t)O_DSYNC
                                                       : 0u);
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    store->file_op = op;
    return true;
}

/* The directory opens first and keeps its slot until the detach: the FSYNC
 * that ends an open goes through it, and the snapshot module's. Its slot
 * and the log's come from the stores' part of the engine's file slots
 * (docs/design/io/engine.md, "Engine file slots"). */
static bool prepare_dir(struct vsr_io *io, uint32_t replica,
                        struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t file = vsr_io_engine_store_slot_alloc(io);
    uint32_t slot;

    if (file == NONE) {
        vsr_io_store_wait(store, -ENFILE);
        return false;
    }
    slot = take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_DIR, file);
    if (slot == NONE) {
        vsr_io_engine_slot_free(io, file);
        return false;
    }
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_OPENAT;
    sqe->flags = VSR_IO_SQE_DIRECT;
    sqe->fd = store->dir_fd;
    sqe->fd2 = (int32_t)file;
    sqe->addr = dir_path(store);
    sqe->op_flags = (uint32_t)(O_RDONLY | O_DIRECTORY);
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    store->file_op = FILE_DIR;
    return true;
}

/* Issues file operation `op`, a RENAMEAT. */
static bool prepare_rename(struct vsr_io *io, uint32_t replica,
                           struct vsr_io_store *store, struct vsr_io_sqe *sqe,
                           uint32_t op, const char *from, const char *to)
{
    uint32_t slot = take_slot(io, VSR_IO_SLOT_FILE, replica, op, 0);

    if (slot == NONE) {
        return false;
    }
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = VSR_IO_SQE_RENAMEAT;
    sqe->fd = store->dir_fd;
    sqe->addr = from;
    sqe->addr2 = to;
    sqe->user_data = vsr_io_slots_user_data(&io->slots, slot);
    store->file_op = op;
    return true;
}

/* The record of the stage of setting a log aside. */
static bool prepare_aside(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t slot;

    if (store->file_op != FILE_NONE) {
        return false;
    }
    switch ((enum aside_stage)store->aside_stage) {
    case ASIDE_CLIENTS:
    case ASIDE_LOG:
        return prepare_rename(io, replica, store, sqe, FILE_ASIDE,
                              store->aside_from, store->aside_to);
    case ASIDE_CLOSE:
        slot = take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_CLOSE, 0);
        if (slot == NONE) {
            return false;
        }
        log_sqe(store, sqe, VSR_IO_SQE_CLOSE,
                vsr_io_slots_user_data(&io->slots, slot));
        store->file_op = FILE_CLOSE;
        return true;
    case ASIDE_DIR_SYNC:
        return prepare_fsync(io, replica, store, sqe, FILE_DIR_SYNC,
                             (int32_t)store->dir_slot);
    case ASIDE_LIST:
    default:
        return prepare_listing(io, replica, store, sqe);
    }
}

/* One creation step (store-format.md, "Recovery", a missing log), derived
 * from the state up to the header: the listing when it started over, the
 * OPENAT of log.tmp, the FALLOCATEs one
 * slot at a time, both superblocks, then the first segment's header through
 * the write planner. The file's FSYNC, the RENAMEAT and the directory's
 * FSYNC follow, by `creation`. */
static bool prepare_create(struct vsr_io *io, uint32_t replica,
                           struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint64_t target =
        STORE_SUPERBLOCKS * block_bytes(store) +
        (uint64_t)store->options.segments * store->options.segment_bytes;
    uint32_t slot;

    if (store->file_op != FILE_NONE || store->superblock_pending != 0) {
        return false;
    }
    switch ((enum creation_stage)store->creation) {
    case CREATION_LIST:
        return prepare_listing(io, replica, store, sqe);
    case CREATION_FLUSH:
        /* Not DATASYNC: the size the FALLOCATEs set is on media too, and
         * O_DSYNC writes alone don't promise it. */
        if (!prepare_fsync(io, replica, store, sqe, FILE_FLUSH,
                           store->log_slot)) {
            return false;
        }
        io->stats.flushes++;
        return true;
    case CREATION_RENAME:
        return prepare_rename(io, replica, store, sqe, FILE_RENAME,
                              store->tmp_path, store->log_path);
    case CREATION_DIR_SYNC:
        return prepare_fsync(io, replica, store, sqe, FILE_DIR_SYNC,
                             (int32_t)store->dir_slot);
    case CREATION_WRITE:
    default:
        break;
    }
    if (store->log_slot < 0) {
        if (store->tmp_path == NULL) {
            store->error = -ENAMETOOLONG;
            store_fail(store, VSR_IO_FAILED);
            return false;
        }
        return prepare_openat(io, replica, store, sqe, FILE_CREATE,
                              store->tmp_path, (uint32_t)(O_CREAT | O_TRUNC));
    }
    if (store->file_size < target) {
        uint64_t chunk = store->options.segment_bytes;

        if (store->file_size == 0) {
            chunk += STORE_SUPERBLOCKS * block_bytes(store);
        }
        slot = take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_ALLOCATE, chunk);
        if (slot == NONE) {
            return false;
        }
        log_sqe(store, sqe, VSR_IO_SQE_FALLOCATE,
                vsr_io_slots_user_data(&io->slots, slot));
        sqe->offset = store->file_size;
        sqe->length = (uint32_t)chunk;
        store->file_op = FILE_ALLOCATE;
        return true;
    }
    if (store->superblock_revision == 0) {
        struct vsr_io_wire_superblock superblock;
        uint32_t length = (uint32_t)(STORE_SUPERBLOCKS * block_bytes(store));

        while (store->generation == 0) {
            vsr_io_engine_random(io, &store->generation,
                                 sizeof(store->generation));
        }
        slot = take_slot(io, VSR_IO_SLOT_SUPER, replica, length, 0);
        if (slot == NONE) {
            return false;
        }
        store->start_segment = 1;
        store->start_slot = 0;
        store->slots = file_slots(store);
        store->superblock_revision = 1;
        superblock_fill(store, &superblock, 1, store->slots, 0);
        for (uint32_t copy = 0; copy < STORE_SUPERBLOCKS; ++copy) {
            vsr_io_codec_put_superblock(
                &superblock, store->superblocks + copy * block_bytes(store),
                store->options.block_bytes);
        }
        log_sqe(store, sqe, VSR_IO_SQE_WRITE,
                vsr_io_slots_user_data(&io->slots, slot));
        sqe->flags |= VSR_IO_SQE_FIXED_BUFFER;
        sqe->buffer_index = (uint16_t)store->region_index;
        sqe->addr = store->superblocks;
        sqe->length = length;
        sqe->offset = 0;
        store->superblock_pending = 1;
        store->superblock_next = 0;
        store->superblock_slot = slot;
        return true;
    }
    if (store->current == NONE) {
        segment_open(store, 0);
    }
    return false; /* The header write follows through the planner. */
}

static bool prepare_open(struct vsr_io *io, uint32_t replica,
                         struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    if (store->file_op != FILE_NONE) {
        return false;
    }
    if (store->log_path == NULL) {
        store->error = -ENAMETOOLONG;
        store_fail(store, VSR_IO_FAILED);
        return false;
    }
    if (store->dir_slot == NONE) {
        return prepare_dir(io, replica, store, sqe);
    }
    if (store->file_slot == NONE) {
        store->file_slot = vsr_io_engine_store_slot_alloc(io);
        if (store->file_slot == NONE) {
            vsr_io_store_wait(store, -ENFILE);
            return false;
        }
    }
    return prepare_openat(io, replica, store, sqe, FILE_PROBE, store->log_path,
                          0);
}

/* The growth FALLOCATE, then the superblock naming the new slot. */
static bool prepare_growth(struct vsr_io *io, uint32_t replica,
                           struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t slot;

    if (store->growth != GROWTH_ALLOCATING || store->file_op != FILE_NONE ||
        store->waits[VSR_IO_STORE_WAIT_GROWTH].state != WAIT_NONE) {
        return false;
    }
    slot = take_slot(io, VSR_IO_SLOT_FILE, replica, FILE_GROW, 0);
    if (slot == NONE) {
        return false;
    }
    log_sqe(store, sqe, VSR_IO_SQE_FALLOCATE,
            vsr_io_slots_user_data(&io->slots, slot));
    sqe->offset = store->file_size;
    sqe->length = (uint32_t)store->options.segment_bytes;
    store->file_op = FILE_GROW;
    try_issued(store, &store->growth_failed);
    return true;
}

/* True while the write path issues nothing: it waits before it makes a failed
 * operation again, or for what is out since a flush failed. */
static bool write_path_held(const struct vsr_io_store *store)
{
    return store->waits[VSR_IO_STORE_WAIT_WRITE].state != WAIT_NONE ||
           store->rewinding != 0;
}

/* Rewrites the superblock into the copy the previous write did not use, or
 * makes that write again, with the same bytes, when it failed. */
static bool prepare_superblock(struct vsr_io *io, uint32_t replica,
                               struct vsr_io_store *store,
                               struct vsr_io_sqe *sqe)
{
    struct vsr_io_wire_superblock superblock;
    bool again = store->superblock_failed != TRY_OK;
    uint64_t floor = again ? store->superblock_sent_floor : store->durable;
    uint32_t copy;
    uint32_t slot;

    if (store->superblock_pending != 0 || write_path_held(store) ||
        (!again && (store->superblock_dirty == 0 || writes_failing(store)))) {
        return false;
    }
    slot = take_slot(io, VSR_IO_SLOT_SUPER, replica, store->options.block_bytes,
                     floor);
    if (slot == NONE) {
        return false;
    }
    if (!again) {
        copy = store->superblock_next;
        store->superblock_next = (copy + 1) % STORE_SUPERBLOCKS;
        store->superblock_revision++;
        store->superblock_sent_floor = floor;
        store->superblock_dirty = 0;
        superblock_fill(store, &superblock, store->superblock_revision,
                        file_slots(store), floor);
        vsr_io_codec_put_superblock(
            &superblock, store->superblocks + copy * block_bytes(store),
            store->options.block_bytes);
    }
    copy = (store->superblock_next + 1) % STORE_SUPERBLOCKS;
    try_issued(store, &store->superblock_failed);
    log_sqe(store, sqe, VSR_IO_SQE_WRITE,
            vsr_io_slots_user_data(&io->slots, slot));
    sqe->flags |= VSR_IO_SQE_FIXED_BUFFER;
    sqe->buffer_index = (uint16_t)store->region_index;
    sqe->addr = store->superblocks + copy * block_bytes(store);
    sqe->length = store->options.block_bytes;
    sqe->offset = copy * block_bytes(store);
    store->superblock_pending = 1;
    store->superblock_slot = slot;
    return true;
}

/* Issues the oldest write that failed, or plans the next one when none did. */
static bool prepare_write(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    struct vsr_io_write *write;
    uint32_t slot;

    if (write_path_held(store)) {
        return false;
    }
    write = write_again(store);
    if (write == NULL &&
        (writes_failing(store) ||
         store->writes_count == store->options.inflight_writes)) {
        return false;
    }
    slot = take_slot(io, VSR_IO_SLOT_WRITE, replica, 0, 0);
    if (slot == NONE) {
        return false;
    }
    if (write == NULL) {
        write = write_plan(store);
    }
    if (write == NULL) {
        vsr_io_slots_free(&io->slots, slot);
        return false;
    }
    io->slots.slots[slot].sub =
        (uint32_t)(write - store->writes); /* Its index. */
    write->slot = slot;
    write->state = WRITE_INFLIGHT;
    try_issued(store, &write->failed);
    log_sqe(store, sqe, VSR_IO_SQE_WRITE,
            vsr_io_slots_user_data(&io->slots, slot));
    sqe->flags |= VSR_IO_SQE_FIXED_BUFFER;
    sqe->buffer_index = (uint16_t)store->region_index;
    sqe->addr = store->ring + write->ring_begin % store->ring_size;
    sqe->length = (uint32_t)(write->ring_end - write->ring_begin);
    sqe->offset = write->file_offset;
    io->stats.writes++;
    return true;
}

/* A SYNC's flush once the written sequence reached flush_target, or the
 * store's own (flush_request); either covers `written` at issue. An own
 * flush leaves a SYNC's request pending when it does not satisfy it. The one
 * after a failed flush waits until all that the failed one was to cover, and
 * the superblock, are written again. */
static bool prepare_flush(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_store *store, struct vsr_io_sqe *sqe)
{
    uint32_t slot;
    bool due;

    if (!flushes(store) || store->flush_slot != NONE ||
        write_path_held(store) || writes_failing(store) ||
        (store->flush_failed != TRY_OK &&
         (written_floor(store) < store->rewritten ||
          store->superblock_dirty != 0 || store->superblock_pending != 0))) {
        return false;
    }
    due = store->flush_pending == FLUSH_DUE &&
          store->written >= store->flush_target;
    if (!due && store->flush_own == 0) {
        return false;
    }
    slot = take_slot(io, VSR_IO_SLOT_FLUSH, replica, 0, store->written);
    if (slot == NONE) {
        return false;
    }
    log_sqe(store, sqe, VSR_IO_SQE_FSYNC,
            vsr_io_slots_user_data(&io->slots, slot));
    sqe->op_flags = VSR_IO_FSYNC_DATASYNC;
    store->flush_slot = slot;
    store->flush_end = written_floor(store);
    store->flush_revision =
        store->superblock_revision - (store->superblock_pending != 0 ? 1 : 0);
    try_issued(store, &store->flush_failed);
    if (due) {
        store->flush_pending = FLUSH_NONE;
    }
    store->flush_own = 0;
    if (store->freeing_flush == FREEING_FLUSH_WANTED) {
        store->freeing_flush = FREEING_FLUSH_INFLIGHT;
    }
    io->stats.flushes++;
    return true;
}

void vsr_io_store_prepare(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_sqe *sqes, uint32_t capacity,
                          uint32_t *count)
{
    struct vsr_io_store *store = &io->replicas[replica].store;
    bool wrote = false;

    if (vsr_io_store_waiting(store)) {
        return; /* The poll that ends the wait precedes a prepare. */
    }
    while (*count < capacity) {
        struct vsr_io_sqe *sqe = &sqes[*count];
        bool issued = false;

        switch ((enum vsr_io_store_state)store->state) {
        case VSR_IO_STORE_OPENING:
            issued = prepare_open(io, replica, store, sqe);
            break;
        case VSR_IO_STORE_CREATING:
            issued = prepare_create(io, replica, store, sqe);
            if (!issued && store->current != NONE && !wrote) {
                issued = wrote = prepare_write(io, replica, store, sqe);
            }
            break;
        case VSR_IO_STORE_READY:
            issued = prepare_growth(io, replica, store, sqe) ||
                     prepare_superblock(io, replica, store, sqe);
            if (!issued && !wrote) {
                issued = wrote = prepare_write(io, replica, store, sqe);
            }
            if (!issued) {
                issued = prepare_flush(io, replica, store, sqe) ||
                         prepare_load(io, replica, store, sqe);
            }
            break;
        case VSR_IO_STORE_RECOVERING:
            issued = prepare_recovery(io, replica, store, sqe);
            if (!issued && store->state == VSR_IO_STORE_SETTING_ASIDE) {
                continue; /* Damage found without a record. */
            }
            break;
        case VSR_IO_STORE_SETTING_ASIDE:
            issued = prepare_aside(io, replica, store, sqe);
            break;
        case VSR_IO_STORE_CLOSED:
        case VSR_IO_STORE_FAILED:
        default:
            break;
        }
        if (!issued) {
            break;
        }
        (*count)++;
    }
}

void vsr_io_store_complete(struct vsr_io *io, uint32_t replica, uint32_t slot,
                           const struct vsr_io_cqe *cqe)
{
    struct vsr_io_store *store = &io->replicas[replica].store;
    const struct vsr_io_slot *entry = &io->slots.slots[slot];
    uint8_t kind = entry->kind;
    uint32_t sub = entry->sub;
    uint64_t cookie = entry->cookie;

    vsr_io_slots_consumed(&io->slots, slot, false);
    switch (kind) {
    case VSR_IO_SLOT_WRITE:
        write_done(store, sub, cqe->result);
        break;
    case VSR_IO_SLOT_FLUSH:
        flush_done(store, cookie, cqe->result);
        break;
    case VSR_IO_SLOT_SUPER:
        superblock_done(store, sub, cookie, cqe->result);
        break;
    case VSR_IO_SLOT_FILE:
        file_done(store, sub, cookie, cqe->result);
        break;
    case VSR_IO_SLOT_LOAD:
        if (sub == RECOVERY_SUB) {
            recovery_read_done(store, cqe->result);
        } else {
            load_done(store, cqe->result);
        }
        break;
    default:
        STORE_ASSERT(false);
        break;
    }
    rewind_try(store);
    if (store->state == VSR_IO_STORE_READY) {
        ops_drain(store);
    }
}

/* The delay of one kind of operation counts from the first poll after the
 * failure. A replica that is stopping doesn't sit it out: an open ends, and
 * what a READY store waits for is tried once more (try_issued). The kinds of
 * vsr_io_store_file_failed have an errno and no delay. */
static void wait_poll(struct vsr_io_store *store,
                      enum vsr_io_store_wait_kind kind, bool stopping,
                      uint64_t now)
{
    struct vsr_io_store_delay *wait = &store->waits[kind];

    if (wait->state == WAIT_NONE) {
        return;
    }
    if (stopping && kind == VSR_IO_STORE_WAIT_OPEN) {
        recovery_fail(store, VSR_IO_CANCELLED); /* A creation's as well. */
        return;
    }
    if (wait->state == WAIT_ASKED) {
        wait->state = WAIT_ARMED;
        wait->deadline = now + wait->delay_ns;
    }
    if (stopping || wait->deadline <= now) {
        wait->state = WAIT_NONE;
        wait->deadline = VSR_NO_DEADLINE;
    }
}

/* The end of the first delay, or VSR_NO_DEADLINE. */
static uint64_t wait_deadline(const struct vsr_io_store *store)
{
    uint64_t first = VSR_NO_DEADLINE;

    for (uint32_t i = 0; i < VSR_IO_STORE_WAITS; ++i) {
        if (store->waits[i].deadline < first) {
            first = store->waits[i].deadline;
        }
    }
    return first;
}

/* Frees the slots that a load, a capture or a write kept until it ended, and
 * asks for a growth that is due. A log without room can't leave either to the
 * next STORE: the core may send none until there is room. It then asks too for
 * the flush that a floor term waits for (decisions/freeing-floor). */
static void room_make(struct vsr_io_store *store)
{
    vsr_io_store_free_segments(store);
    if (store->growth == GROWTH_NONE && growth_due(store)) {
        store->growth = GROWTH_ALLOCATING;
    } else {
        growth_drop(store);
    }
    if (reclaim_pending(store) && store->written > store->flushed &&
        vsr_io_store_entry_room(store) == 0) {
        flush_request(store);
    }
}

void vsr_io_store_poll(struct vsr_io *io, uint32_t replica, uint64_t now)
{
    struct vsr_io_replica *owner = &io->replicas[replica];
    struct vsr_io_store *store = &owner->store;
    uint64_t flush;

    for (uint32_t i = 0; i < VSR_IO_STORE_WAITS; ++i) {
        wait_poll(store, (enum vsr_io_store_wait_kind)i, owner->stopping != 0,
                  now);
    }
    if (store->state == VSR_IO_STORE_READY) {
        /* Sync delay: the first SYNC of a batch starts it. */
        if (store->flush_pending == FLUSH_WANTED) {
            if (store->options.sync_delay_ns == 0) {
                store->flush_pending = FLUSH_DUE;
            } else {
                store->flush_pending = FLUSH_NONE;
                store->flush_deadline = now + store->options.sync_delay_ns;
            }
        }
        /* Write-behind cadence: a flush interval after the first
         * unflushed write. */
        if (replicated(store) && flushes(store) &&
            store->written > store->flushed &&
            store->flush_pending == FLUSH_NONE && store->flush_slot == NONE &&
            store->flush_deadline == VSR_NO_DEADLINE &&
            store->flush_failed == TRY_OK) {
            store->flush_deadline = now + flush_interval(store);
        }
        if (store->flush_deadline <= now) {
            store->flush_deadline = VSR_NO_DEADLINE;
            store->flush_pending = FLUSH_DUE;
            if (store->written > store->flush_target) {
                store->flush_target = store->written;
            }
        }
        /* Idle floor (decisions/durable-floor). */
        if (store->durable > store->superblock_floor &&
            store->packed_since_durable == 0 &&
            store->idle_deadline == VSR_NO_DEADLINE &&
            store->superblock_dirty == 0 && store->superblock_pending == 0 &&
            store->superblock_failed == TRY_OK) {
            store->idle_deadline = now + flush_interval(store);
        }
        if (store->idle_deadline <= now) {
            store->idle_deadline = VSR_NO_DEADLINE;
            if (store->packed_since_durable == 0 &&
                store->durable > store->superblock_floor) {
                store->superblock_dirty = 1;
            }
        }
        stores_drain(store);
        syncs_settle(store);
    }
    ops_drain(store);
    if (store->state == VSR_IO_STORE_READY) {
        room_make(store);
    }
    /* In durable mode the sync delay has a handle of its own. */
    flush = replicated(store)
                ? vsr_io_store_deadline(store)
                : earlier(store->idle_deadline, wait_deadline(store));
    vsr_io_deadlines_arm(&io->deadlines, owner->deadline_sync,
                         replicated(store) ? VSR_NO_DEADLINE
                                           : store->flush_deadline);
    vsr_io_deadlines_arm(&io->deadlines, owner->deadline_flush, flush);
}

uint64_t vsr_io_store_deadline(const struct vsr_io_store *store)
{
    if (store == NULL) {
        return VSR_NO_DEADLINE;
    }
    return earlier(earlier(store->flush_deadline, store->idle_deadline),
                   wait_deadline(store));
}

/* -------------------------------------------------------------------------
 * Status and close
 * ---------------------------------------------------------------------- */

int vsr_io_store_close(struct vsr_io_store *store)
{
    if (store == NULL) {
        return VSR_EINVAL;
    }
    if (writes_inflight(store) > 0 || store->flush_slot != NONE ||
        store->superblock_pending != 0 || store->file_op != FILE_NONE ||
        store->cold_active != 0 || store->recovery.io_slot != NONE) {
        return VSR_EBUSY;
    }
    recovery_release_slab(store);
    store->log_slot = -1;
    store->file_slot = NONE;
    store->dir_slot = NONE;
    store->state = VSR_IO_STORE_CLOSED;
    return VSR_OK;
}

void vsr_io_store_status(const struct vsr_io_store *store,
                         struct vsr_io_store_status *status)
{
    if (store == NULL || status == NULL) {
        return;
    }
    memset(status, 0, sizeof(*status));
    status->readable = store->readable;
    status->written = store->written;
    status->durable = store->durable;
    status->log_begin = store->log_begin;
    status->log_end = store->log_end;
    status->unwritten_bytes = store->head - written_floor(store);
    for (uint32_t i = 0; i < store->slots; ++i) {
        if (store->segments[i].number != 0) {
            status->live_segments++;
            status->used_bytes += store->segments[i].used;
        }
    }
    status->capacity_bytes =
        (uint64_t)store->slots * store->options.segment_bytes;
    status->entries = (uint32_t)(store->log_end - store->log_begin);
    status->clients = store->clients_count;
    status->room = store->room;
    status->error = store->error;
    status->refused = store->refused;
    status->damaged = store->damaged;
    status->aside_files = store->aside_files;
    memcpy(status->aside, store->aside, sizeof(status->aside));
    status->waiting = store->waiting;
}

int32_t vsr_io_store_media(const struct vsr_io_store *store, uint64_t sequence)
{
    if (sequence <= durable_now(store)) {
        return VSR_IO_OK;
    }
    return store->state == VSR_IO_STORE_FAILED ? VSR_IO_FAILED : VSR_IO_RETRY;
}

/* -------------------------------------------------------------------------
 * RECLAIM and freeing (store-format.md, "Freeing")
 * ---------------------------------------------------------------------- */

int vsr_io_store_reclaim(struct vsr_io_store *store, uint64_t op,
                         uint64_t oldest)
{
    if (store == NULL || op == 0) {
        return VSR_EINVAL;
    }
    if (store->state == VSR_IO_STORE_FAILED) {
        complete(store, op, VSR_IO_FAILED, NONE, NULL);
        return VSR_OK;
    }
    if (store->state != VSR_IO_STORE_READY || oldest > store->readable + 1) {
        return VSR_EINVAL;
    }
    if (oldest > store->reclaim) {
        store->reclaim = oldest;
        reclaim_apply(store);
    }
    complete(store, op, VSR_IO_OK, NONE, NULL);
    stores_drain(store); /* A STORE held for a slot may have one now. */
    return VSR_OK;
}

/* The freeing floor but for a running capture's term. */
static uint64_t readers_floor(const struct vsr_io_store *store)
{
    uint64_t floor;

    /* The oldest record of a retained entry, or every record when the log is
     * empty; then every truncated version kept. Sequences never decrease along
     * the ring from again_end on, so the first live op there is the last to
     * look at; below it ops that an APPEND named again are in no order. */
    floor = store->readable + 1;
    for (uint64_t op = store->retained_begin; op < store->log_end; ++op) {
        const struct vsr_io_op_ref *ref = op_current(store, op);

        if (ref != NULL) {
            if (ref->sequence < floor) {
                floor = ref->sequence;
            }
            if (op >= store->again_end) {
                break;
            }
        }
    }
    for (uint32_t i = 0; i < store->versions_count; ++i) {
        if (store->versions[i].appended < floor) {
            floor = store->versions[i].appended;
        }
    }
    if (store->reclaimed < floor) {
        floor = store->reclaimed;
    }
    /* The base covers or replaces every client's record through it:
     * only a CLIENTS change above it is in the log alone. */
    if (store->clients_sequence > store->client_base_floor &&
        store->client_base_floor + 1 < floor) {
        floor = store->client_base_floor + 1;
    }
    return floor;
}

uint64_t vsr_io_store_free_floor(const struct vsr_io_store *store)
{
    uint64_t floor;

    if (store == NULL) {
        return 0;
    }
    floor = readers_floor(store);
    return store->capture_floor < floor ? store->capture_floor : floor;
}

/* True when every byte packed into the slot was written: nothing of it
 * is planned, in flight or waiting for a header. */
static bool segment_quiescent(const struct vsr_io_store *store, uint32_t slot)
{
    uint64_t floor = written_floor(store);

    for (uint32_t i = 0; i < store->extents_count; ++i) {
        const struct vsr_io_extent *extent = extent_at(store, i);

        if (extent->segment == slot &&
            extent->ring_offset + extent->length > floor) {
            return false;
        }
    }
    return true;
}

/* True when a queued load still has a record to read from the slot. */
static bool segment_loading(const struct vsr_io_store *store, uint32_t slot)
{
    for (uint32_t i = 0; i < store->loads_count; ++i) {
        const struct vsr_io_pending_load *load = &store->loads[ring_slot(
            store->loads_head, i, store->limits.operations)];
        const struct vsr_io_load_ref *refs = load_refs(store, load);

        if (load->base != 0) {
            continue;
        }
        for (uint32_t k = 0; k < load->count; ++k) {
            if (segment_of(store, refs[k].offset) == slot) {
                return true;
            }
        }
    }
    return false;
}

void vsr_io_store_free_segments(struct vsr_io_store *store)
{
    uint64_t floor;
    uint32_t start = NONE;
    bool freed = false;

    if (store == NULL || store->state != VSR_IO_STORE_READY) {
        return;
    }
    floor = vsr_io_store_free_floor(store);
    for (uint32_t slot = 0; slot < store->slots; ++slot) {
        struct vsr_io_segment *segment = &store->segments[slot];

        if (segment->number == 0 || segment->phase != VSR_IO_SEGMENT_SEALED ||
            segment->last_sequence >= floor ||
            !segment_quiescent(store, slot) || segment_loading(store, slot)) {
            continue;
        }
        /* Its extents die: the file bytes they name may be rewritten. */
        for (uint32_t i = 0; i < store->extents_count; ++i) {
            struct vsr_io_extent *extent = extent_at(store, i);

            if (extent->segment == slot) {
                extent->segment = NONE;
            }
        }
        memset(segment, 0, sizeof(*segment));
        segment->header_write = NONE;
        segment->phase = VSR_IO_SEGMENT_FREEING;
        freed = true;
    }
    if (!freed) {
        return;
    }
    /* The start segment: the live one with the smallest number, named by
     * a superblock write before any freed slot is reused. */
    for (uint32_t slot = 0; slot < store->slots; ++slot) {
        if (store->segments[slot].number != 0 &&
            (start == NONE ||
             store->segments[slot].number < store->segments[start].number)) {
            start = slot;
        }
    }
    if (start != NONE) {
        store->start_segment = store->segments[start].number;
        store->start_slot = start;
    }
    store->superblock_dirty = 1;
}

/* -------------------------------------------------------------------------
 * Captures and base files
 * ---------------------------------------------------------------------- */

uint32_t vsr_io_store_snapshot_clients(struct vsr_io_store *store,
                                       struct vsr_io_client_snapshot *out,
                                       uint32_t capacity)
{
    uint64_t floor = UINT64_MAX;
    uint32_t n = 0;

    if (store == NULL || out == NULL) {
        return 0;
    }
    for (uint32_t i = 0; i < store->clients_capacity; ++i) {
        struct vsr_io_client *entry = &store->clients[i];

        if (id_zero(entry->id)) {
            continue;
        }
        entry->capture_offset = UINT64_MAX;
        if (entry->current.number == 0) {
            continue;
        }
        if (n < capacity) {
            out[n].id = entry->id;
            out[n].record = entry->current;
        }
        if (entry->current.sequence != 0 &&
            !record_live(store, entry->current.offset,
                         entry->current.sequence) &&
            entry->base_offset != UINT64_MAX) {
            /* Its slot was freed under the base: the capture copies it
             * from the base file, like a record only the file has. */
            if (n < capacity) {
                memset(&out[n].record, 0, sizeof(out[n].record));
                out[n].record.number = entry->current.number;
                out[n].record.op = entry->current.op;
                out[n].record.offset = entry->base_offset;
            }
        } else if (entry->current.sequence != 0 &&
                   entry->current.sequence < floor) {
            floor = entry->current.sequence;
        }
        n++;
    }
    store->capture_floor = floor;
    return n;
}

void vsr_io_store_capture_offset(struct vsr_io_store *store,
                                 struct vsr_id client, uint64_t offset)
{
    struct vsr_io_client *entry;

    if (store == NULL) {
        return;
    }
    entry = client_find(store, client);
    if (entry != NULL) {
        entry->capture_offset = offset;
    }
}

void vsr_io_store_capture_end(struct vsr_io_store *store, struct vsr_id id,
                              uint64_t sequence)
{
    if (store == NULL) {
        return;
    }
    if (!id_zero(id)) {
        store->last_capture = id;
        store->last_capture_sequence = sequence;
    }
    store->capture_floor = UINT64_MAX;
    stores_drain(store); /* A STORE held for a slot may free one now. */
}

void vsr_io_store_base_set(struct vsr_io_store *store, struct vsr_id id,
                           uint64_t sequence)
{
    if (store == NULL) {
        return;
    }
    base_apply(store, id, sequence, store->readable,
               id_equal(id, store->last_capture) ? BASE_FROM_CAPTURE
                                                 : BASE_FROM_FILE);
    stores_drain(store);
}

void vsr_io_store_base_begin(struct vsr_io_store *store)
{
    if (store == NULL) {
        return;
    }
    for (uint32_t i = 0; i < store->clients_capacity; ++i) {
        store->clients[i].next_offset = UINT64_MAX;
    }
    /* The entries only an abandoned load held. */
    clients_sweep(store, keep_nonempty);
    if (store->base_state == BASE_WANTED) {
        store->base_state = BASE_LOADING;
        try_issued(store, &store->base_failed);
    }
}

int vsr_io_store_base_record(struct vsr_io_store *store,
                             const struct vsr_io_wire_client_record *record,
                             uint64_t file_offset)
{
    struct vsr_io_client *entry;
    struct vsr_id client;
    uint64_t number;
    uint64_t op;

    if (store == NULL || record == NULL) {
        return VSR_EINVAL;
    }
    client.hi = record->client_hi;
    client.lo = record->client_lo;
    if (id_zero(client) || record->number == 0 || file_offset == UINT64_MAX) {
        return VSR_EINVAL;
    }
    entry = client_get(store, client);
    if (entry == NULL) {
        return VSR_ELIMIT;
    }
    /* A RESTORE replaces the table, so its records compete only with
     * others from the same file. Other loads merge with the current one. */
    if (client_staged(entry)) {
        number = entry->next_number;
        op = entry->next_op;
    } else if (store->base_state == BASE_LOADING &&
               store->base_kind == BASE_RESTORE) {
        number = 0;
        op = 0;
    } else {
        number = entry->current.number;
        op = entry->current.op;
    }
    if (record->number < number) {
        return VSR_OK; /* A later record is known: not covered by this one. */
    }
    if (record->number == number && record->op != op) {
        return VSR_EINVAL;
    }
    entry->next_number = record->number;
    entry->next_op = record->op;
    entry->next_offset = file_offset;
    return VSR_OK;
}

void vsr_io_store_base_end(struct vsr_io_store *store, struct vsr_id id,
                           uint64_t sequence)
{
    if (store == NULL) {
        return;
    }
    if (store->base_state == BASE_LOADING &&
        store->base_kind != BASE_RECOVERY) {
        store->base_state = BASE_LOADED; /* Applied when packed. */
        return;
    }
    /* Nothing waits (recovery, or a call outside a held transaction):
     * the file is the base now. */
    if (store->base_state == BASE_LOADING) {
        store->base_state = BASE_LOADED;
    }
    base_apply(store, id, sequence, store->readable, BASE_FROM_FILE);
}

bool vsr_io_store_base_wanted(const struct vsr_io_store *store,
                              struct vsr_id *id, uint64_t *sequence)
{
    if (store == NULL || store->base_state != BASE_WANTED ||
        vsr_io_store_waiting(store) ||
        store->waits[VSR_IO_STORE_WAIT_FILE_LOAD].state != WAIT_NONE) {
        return false;
    }
    if (id != NULL) {
        *id = store->base_id;
    }
    if (sequence != NULL) {
        *sequence = store->base_sequence;
    }
    return true;
}

void vsr_io_store_base_resume(struct vsr_io_store *store, int32_t status)
{
    uint64_t op;

    if (store == NULL || store->base_state == BASE_NONE) {
        return;
    }
    if (store->base_kind == BASE_RECOVERY) {
        if (status == VSR_IO_RETRY) {
            /* The module says no more than that: its error has the errno. */
            store->base_state = BASE_WANTED;
            if (!open_waits(store, store_replica(store)->snapshots.error)) {
                vsr_io_store_wait(store, -EAGAIN);
            }
            return;
        }
        /* Step 7 of recovery: a load that never began covers nothing. */
        if (status == VSR_IO_OK && store->base_state == BASE_WANTED) {
            vsr_io_store_base_begin(store);
            vsr_io_store_base_end(store, store->base_id, store->base_sequence);
        }
        store->base_state = BASE_NONE;
        if (status == VSR_IO_REFUSED) {
            /* The reason is the module's, if it gave one. */
            (void)vsr_io_store_refuse(store, VSR_IO_STORE_REFUSED_LIMITS);
        }
        recovery_base_done(store, status);
        return;
    }
    if (status == VSR_IO_RETRY) {
        store->base_state = BASE_WANTED;
        try_failed(store, VSR_IO_STORE_WAIT_FILE_LOAD, &store->base_failed,
                   store_replica(store)->snapshots.error);
        return;
    }
    store->base_failed = TRY_OK;
    wait_clear(store, VSR_IO_STORE_WAIT_FILE_LOAD);
    if (status == VSR_IO_REFUSED) {
        status = VSR_IO_FAILED; /* Of a recovery only. */
    }
    if (status == VSR_IO_OK) {
        if (store->base_state == BASE_WANTED) {
            vsr_io_store_base_begin(store); /* Nothing loaded: empty. */
        }
        store->base_state = BASE_LOADED;
        stores_drain(store);
        return;
    }
    /* The held transaction fails with the status, which fences the
     * replica (vsr.h); the store follows. */
    op = store->base_op;
    store->base_state = BASE_NONE;
    if (store->stores_count > 0 && stores_at(store, 0)->op == op) {
        stores_pop(store);
        complete(store, op, status, NONE, NULL);
    }
    store_fail(store, VSR_IO_FAILED);
}
