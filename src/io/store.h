#ifndef VSR_IO_STORE_H
#define VSR_IO_STORE_H

#include "io/codec.h"
#include "vsr-io.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Store: the indexed log of one replica (docs/design/io/store.md, and
 * docs/design/io/store-format.md, "Recovery"). A sans-IO planner over the
 * on-disk layout of wire.h: it consumes the core's LOAD, STORE, SYNC and
 * RECLAIM ops in emission order, packs records into the TAIL RING, keeps every
 * index, plans writes, flushes and reads as executor records through prepare,
 * consumes their completions, and queues the completions the core must see. It
 * never calls the executor and never allocates.
 *
 * Physical rules (decisions/blocks-never-rewritten and
 * decisions/freeing-floor):
 *   - a block that was written is never given other bytes; every write starts
 *     at a block boundary, covers whole blocks, and pads its last block with a
 *     PAD marker; the next write starts at the next block boundary;
 *   - records pack back to back inside a write; a record never crosses a
 *     segment boundary or a ring wrap;
 *   - the tail ring mirrors the file byte for byte over the ranges it
 *     holds (an EXTENT maps a ring range to a file range), so writes are
 *     issued straight from the ring with FIXED_BUFFER, and a hot LOAD's
 *     records are copied from it into a slab (decisions/hot-load-copies);
 *   - a STORE completes when its record is packed and indexed; besides
 *     waiting for a base file, a segment slot, the log's creation or an
 *     earlier held STORE, it is held only when its record would overwrite
 *     ring bytes not yet on media or when unwritten bytes exceed
 *     write_behind_bytes. The layout rule cache_bytes >= write_behind_bytes
 *     + 2 * max_record_bytes + 2 * header_bytes + block_bytes, checked at
 *     attach, guarantees this wait always ends (a
 *     seal packs a segment header at the next block boundary, possibly
 *     after a ring wrap, before the record; decisions/tail-ring), once the
 *     disk works;
 *   - a write, a flush, a growth or a cold read that fails is made again until
 *     it succeeds (decisions/store-waits-for-disk), and a failed flush has the
 *     bytes it was to cover written again first, from the ring
 *     (decisions/failed-flush-writes-again);
 *   - every record carries `flushed`, the store's `durable` when it was
 *     packed, and every superblock and segment header a durable_floor;
 *     recovery's floor F is the maximum over all of them and a scan that
 *     ends below F is damage (decisions/durable-floor). When `durable`
 *     passes the floor of the newest superblock and no record is packed within
 *     flush_interval_ns (100 ms when zero), an idle superblock write
 *     records the new floor.
 *
 * Index rules:
 *   - the OP RING maps every op in [retained_begin, log_end) to its record;
 *     retained_begin is the ring's lower bound, which RECLAIM advances and
 *     a rewinding RESTORE resets; the ring holds max_entries and a STORE that
 *     would exceed it fails with FAILED (fenced, an invariant);
 *   - a version removed by TRUNCATE or rewinding RESTORE, or replaced by an
 *     APPEND of held entries, moves to the VERSIONS table with its
 *     validity range [appended, truncated) until RECLAIM passes it; the
 *     table holds max_entries rows too, and a STORE that needs more than
 *     are free is held (decisions/truncate-waits-for-versions);
 *   - the CLIENT TABLE holds one entry per incarnation the store knows:
 *     its latest completed record, its latest retained entry and its offset
 *     in the current base file. The core admits new ones up to max_clients, and
 *     the table has twice that many entries, for a log that replaces another
 *     (decisions/core-admits-clients); a completed record past max_clients
 *     fails. One version suffices because the engine routes the LOADs
 *     of a core update before its STOREs and never queues a LOAD behind a
 *     held STORE, so a CLIENT or REQUEST load is processed with `readable`
 *     equal to the sequence it names (decisions/one-client-record-version);
 *   - the SEGMENT TABLE maps slots to segment numbers and sequence ranges;
 *     a slot is freed when its last sequence is below every floor: the
 *     record of the oldest retained entry, every kept version, the RECLAIM
 *     revision as far as it applies, the client base plus one while a
 *     CLIENTS change is above it, and any capture still reading from it;
 *   - the store counts the entries that the log still takes once it has kept
 *     back what a checkpoint needs (decisions/log-room); the engine gives the
 *     number to the core.
 */

#define VSR_IO_TRIM_HISTORY 64u /* TRIM/RESTORE events kept for RECLAIM. */
/* Reads of a range of a recovery's files before it is damage
 * (decisions/an-open-waits-for-resources). */
#define VSR_IO_STORE_RANGE_READS 4u

enum vsr_io_store_state {
    VSR_IO_STORE_CLOSED,
    VSR_IO_STORE_OPENING,       /* OPENAT of the directory, then the log. */
    VSR_IO_STORE_CREATING,      /* A missing log: made as log.tmp (OPENAT,
                                fallocate, superblocks, header, flush),
                                renamed, the directory flushed. */
    VSR_IO_STORE_RECOVERING,    /* STATX, superblocks, headers, scan, the
                                application's image, clients file, flushes,
                                superblock, the strays unlinked, the
                                directory's flush. Under NEW and JOIN the
                                directory listed, over an empty log or before
                                CREATING. */
    VSR_IO_STORE_SETTING_ASIDE, /* RECOVER of a damaged or missing log: the
                                   directory listed, the clients files and the
                                   log renamed, the directory's flush; then
                                   CREATING. */
    VSR_IO_STORE_READY,
    VSR_IO_STORE_FAILED /* Fenced; completes everything with FAILED. */
};

enum vsr_io_segment_phase {
    VSR_IO_SEGMENT_FREE,
    VSR_IO_SEGMENT_HEADER,  /* Header packed; its write not yet complete. */
    VSR_IO_SEGMENT_OPEN,    /* Records may be packed into it. */
    VSR_IO_SEGMENT_SEALED,  /* Full; records only read. */
    VSR_IO_SEGMENT_FREEING, /* Freed; reused only once the superblock
                               naming the new start segment is on disk. */
    VSR_IO_SEGMENT_FLUSHING /* That superblock write completed; in
                               FDATASYNC mode a flush issued since must
                               complete before the slot is reused
                               (decisions/freeing-floor). */
};

struct vsr_io_segment {
    uint64_t number; /* 0: free slot. */
    uint64_t first_sequence;
    uint64_t last_sequence;
    uint64_t used;         /* Bytes packed, header included. */
    uint32_t phase;        /* enum vsr_io_segment_phase */
    uint32_t header_write; /* Write index while HEADER, else NONE. */
    uint32_t run;          /* Run that wrote its header (the successor
                              rule of recovery,
                              decisions/recovery-successor-rule). */
    uint32_t reserved;
};

/* Op ring entry: the current version of one op. */
struct vsr_io_op_ref {
    uint64_t op;       /* 0: empty slot. */
    uint64_t sequence; /* Record that appended it. */
    uint64_t offset;   /* File offset of that record. */
    uint32_t length;   /* Record bytes. */
    uint32_t change;   /* Change index inside the record. */
    uint32_t index;    /* Entry index inside the APPEND. */
    uint32_t reserved;
    struct vsr_id client; /* Zero for NOOP entries. */
    uint64_t previous;    /* Previous retained op of the same client; 0. */
};

/* A truncated version kept for older revisions. */
struct vsr_io_version {
    uint64_t op;
    uint64_t appended;  /* Valid at revisions >= appended... */
    uint64_t truncated; /* ...and < truncated. */
    uint64_t offset;
    uint32_t length;
    uint32_t change;
    uint32_t index;
    uint32_t reserved;
    struct vsr_id client;
};

/* Location of a completed client record. */
struct vsr_io_client_version {
    uint64_t number; /* Request number; 0: none. */
    uint64_t op;
    uint64_t sequence; /* CLIENTS record; 0 when only the base file has it. */
    uint64_t offset;   /* Record offset in the log, or in the base file. */
    uint32_t length;
    uint32_t change;
    uint32_t index; /* Client record index inside the change. */
    uint32_t reserved;
};

struct vsr_io_client {
    struct vsr_id id; /* Zero: an empty bucket (deletion shifts the probe
                         chain back; no tombstone is used). */
    struct vsr_io_client_version current;
    uint64_t base_offset;    /* Record offset in the current base file, or
                                UINT64_MAX; valid when current.sequence is at
                                or below the client base. */
    uint64_t capture_offset; /* Offset written by the latest capture, or
                                UINT64_MAX (reset by snapshot_clients). */
    uint64_t next_offset;    /* The record staged from the base file being
                                loaded (base_record until the file is
                                applied): its offset, or UINT64_MAX... */
    uint64_t next_number;    /* ...its request number... */
    uint64_t next_op;        /* ...and its op. */
    uint64_t retained;       /* Latest retained entry op; 0 none. */
};

/* Ring <-> file mapping; a FIFO of extents in packing order. An extent
 * never crosses a segment boundary or a ring wrap, so its file and ring
 * ranges are both contiguous. */
struct vsr_io_extent {
    uint64_t file_offset;
    uint64_t ring_offset;   /* Unwrapped: monotonic; wrapped = mod size. */
    uint64_t length;        /* Bytes mirrored; grows while newest. */
    uint64_t last_sequence; /* Last record ending inside it; 0 none. */
    uint32_t segment;       /* Slot the range belongs to. */
    uint32_t header;        /* 1 when it begins with the slot's header. */
};

/* One physical write of whole blocks from the ring. */
struct vsr_io_write {
    uint32_t slot;       /* Slot table index or NONE. */
    uint32_t state;      /* 0 free, 1 failed, to be issued again, 2 in flight,
                            3 complete. */
    uint64_t ring_begin; /* Unwrapped ring range. */
    uint64_t ring_end;
    uint64_t file_offset;
    uint64_t last_sequence; /* Last record ending inside it; 0 none. */
    uint32_t segment;       /* Slot written. */
    uint32_t header;        /* 1 when it carries a segment header. */
    uint32_t failed;        /* Private: whether it goes out again. */
    uint32_t reserved;
};

/* A held STORE completion. */
struct vsr_io_pending_store {
    uint64_t op;
    const struct vsr_store *transaction;
    uint64_t sequence;
    size_t bytes; /* Encoded record bytes. */
};

struct vsr_io_pending_sync {
    uint64_t op;
    uint64_t sequence;
};

/* One record a LOAD reads: resolved against the indexes when the LOAD is
 * accepted (decisions/one-client-record-version), decoded when the bytes are at
 * hand. */
struct vsr_io_load_ref {
    uint64_t offset;   /* Record offset in the log, or in the base file. */
    uint64_t sequence; /* Expected record sequence; 0 for a base record. */
    uint32_t length;   /* Record bytes; 0 for a base record (unknown). */
    uint32_t change;
    uint32_t index;
    uint32_t copy; /* A hot load: where the record's copy starts in the
                      slab. */
};

/* A LOAD not yet completed: its records are in load_refs; hot ones wait
 * only for a lease and a slab, whatever is ahead of them, cold ones, in their
 * order, for the one read in flight per replica. */
struct vsr_io_pending_load {
    uint64_t op;
    struct vsr_store_read read;
    uint32_t state;  /* 0 queued, 1 reading, 2 read, waiting for a lease. */
    uint32_t count;  /* Records resolved (load_refs). */
    uint32_t slab;   /* Cold read slab or NONE. */
    uint32_t slot;   /* Its executor slot while reading. */
    uint32_t base;   /* 1: the record is read from the base file. */
    uint32_t refs;   /* Its block of load_refs, which moves with it when the
                        queue closes up behind a load answered past others. */
    uint32_t failed; /* 1: its last cold read failed; its end settles the
                        reads' wait. */
    uint32_t reserved;
    uint64_t offset; /* Cold read: file range read into the slab. */
    uint64_t length;
    uint64_t got; /* Bytes the read returned. */
};

/* Completion the engine turns into a COMPLETE event for the core. */
struct vsr_io_completion {
    uint64_t op;
    int32_t status;
    uint32_t lease; /* Engine lease index or NONE. */
    const void *data;
};

struct vsr_io_trim_event {
    uint64_t sequence;
    uint64_t log_begin;
};

/* Recovery state (store-format.md, "Recovery"): one step at a time through
 * prepare and complete; the reads go into a pool slab, the superblocks into
 * their tail blocks, and the ring is scratch until the store is READY. */
struct vsr_io_recovery {
    uint32_t stage;         /* Private stage enumeration. */
    uint32_t slot;          /* Segment slot whose header is read, then
                               the one being scanned. */
    uint32_t slab;          /* Pool slab of the reads, or NONE. */
    uint32_t io_slot;       /* Executor slot of the read in flight, NONE. */
    uint32_t named;         /* 1 when the superblock carries an identity,
                               the one the options name. */
    uint32_t started;       /* 1 once the start segment's header was read. */
    uint32_t last_slot;     /* Slot holding the last valid record, else
                               the start slot. */
    uint32_t mode;          /* Private: replaying the chain, or sweeping
                               for floors only (decisions/durable-floor). */
    uint32_t record_run;    /* Run of the last valid record (the start
                            header's before one): a record of a later run
                            carries flushed >= its predecessor's sequence
                            (decisions/log-format). */
    uint64_t offset;        /* File offset of the chunk in the slab. */
    uint64_t position;      /* File offset of the next record to judge. */
    uint64_t sequence;      /* Last valid record replayed. */
    uint32_t run;           /* Run of the last valid record (or header). */
    uint32_t retried;       /* 1 once the range at retry_offset was read
                               a second time (decisions/durable-floor). */
    uint64_t retry_offset;  /* File offset of that range. */
    uint64_t expected;      /* Bytes the file holds of the range the last
                               read asked for: fewer are a short count. */
    uint32_t range_reads;   /* Reads in a row that could not bring that
                               range. */
    uint64_t durable_floor; /* F: max of the superblock's and headers'
                               floors and every valid record's flushed. */
    uint64_t resume;        /* File offset of the block after the last
                               valid record: where writing resumes. */
    uint64_t chain_resume;  /* While sweeping the dead tail of a block
                               (decisions/recovery-flush-and-resume): the
                               block boundary at which the chain resumes; 0
                               when not. */
    uint64_t load_op;       /* The RECOVERY load op to complete. */
    uint32_t refilled;      /* 1 once an APPEND named again an op that no
                               record replayed so far held: the clients'
                               retained entries are rebuilt at the end. */
};

/* One pass over the directory (store-open.md, "Listing the directory"): a run
 * of GETDENTS into the ring, which is scratch meanwhile. */
struct vsr_io_listing {
    uint64_t position; /* Where the entry after the last one looked at is. */
    uint32_t filled;   /* Bytes of entries in the ring, 0 at the end... */
    uint32_t at;       /* ...and the first one not looked at. */
    uint32_t changed;  /* 1 once the pass renamed or unlinked a file: another
                          follows. */
    uint32_t clients;  /* 1 once NEW or JOIN saw a clients file. */
    uint32_t files;    /* Files set aside among those looked at... */
    uint64_t suffixes[VSR_IO_STORE_ASIDE]; /* ...and their first suffixes. */
};

struct vsr_io_replica;

/* The class of a failed operation, by its negative errno. An open treats each
 * as store-open.md says ("Shortages and errors"). A READY store makes a write,
 * a flush, a growth or a cold read that failed with any but the last again,
 * without limit (store.md, "Failed operations of a running store"). */
enum vsr_io_store_fault {
    VSR_IO_STORE_FAULT_SHORTAGE, /* The engine's shortage list:
                                    vsr_io_errno_class (io/errors.h) */
    VSR_IO_STORE_FAULT_ROOM,     /* ENOSPC, EDQUOT */
    VSR_IO_STORE_FAULT_RANGE,    /* EIO, ENODATA, EILSEQ, EBADMSG, EUCLEAN */
    VSR_IO_STORE_FAULT_ERROR     /* anything else */
};
enum vsr_io_store_fault vsr_io_store_fault(int32_t result);

/* What the store waits for before it makes a failed operation again, each with
 * a delay of its own. The status names the errno of the first that has one. The
 * last three are the snapshot module's clients files: the store paces the
 * loads, and only keeps the errno of the other two for the status
 * (vsr_io_store_file_failed). */
enum vsr_io_store_wait_kind {
    VSR_IO_STORE_WAIT_OPEN,       /* The record of an open. */
    VSR_IO_STORE_WAIT_WRITE,      /* Record, header and superblock writes, and
                                 flushes. */
    VSR_IO_STORE_WAIT_GROWTH,     /* The FALLOCATE of a growth. */
    VSR_IO_STORE_WAIT_READ,       /* The cold read of the first cold LOAD. */
    VSR_IO_STORE_WAIT_FILE_LOAD,  /* The load of the clients file that a held
                                     RESTORE or PUBLISH needs. */
    VSR_IO_STORE_WAIT_FILE_WRITE, /* A CAPTURE or FETCH, taken again by the
                                     core. */
    VSR_IO_STORE_WAIT_FILE_SYNC,  /* A SNAPSHOT_SYNC, the same. */
    VSR_IO_STORE_WAITS
};

struct vsr_io_store_delay {
    uint32_t state;    /* Private stage. */
    int32_t error;     /* Positive errno, from the failure until what failed
                          succeeds; or zero. */
    uint64_t delay_ns; /* The last delay; 0 after a success. */
    uint64_t deadline; /* Its end, once a poll started it. */
};

/* What the log pays for the core's records, worst cases in whole blocks
 * (decisions/log-room). */
struct vsr_io_store_costs {
    uint64_t record;  /* One without entries, results or a manifest. */
    uint64_t apply;   /* What an entry in the log still costs: its commitment
                         and its result. */
    uint64_t copy;    /* A record with one entry: what each entry in the log
                         owes for being stored again
                         (decisions/uncommitted-tail-moves). */
    uint64_t entry;   /* A new entry: its record, its `copy` and `apply`. */
    uint64_t reserve; /* Kept back for checkpoints, starts and view changes. */
    uint64_t usable;  /* What a slot takes for sure. */
};

struct vsr_io_store {
    struct vsr_io_replica *replica; /* The replica embedding the store (set
                                       by init): LOAD results take its
                                       leases and its engine's pool. */
    struct vsr_io_store_options options;
    struct vsr_limits limits;
    uint32_t state;      /* enum vsr_io_store_state */
    uint32_t start_mode; /* enum vsr_start_mode */
    int32_t log_slot;    /* Registered file slot of the log; -1 none. */
    uint32_t dir_slot;   /* Engine file slot of the open directory, or NONE. */
    int32_t dir_fd;      /* AT_FDCWD or VSR_SIM_ROOT; paths are relative. */
    const char *path;    /* Directory, borrowed from attach. */
    uint64_t generation;
    uint32_t run;
    uint32_t header_blocks;
    uint64_t header_bytes;
    uint64_t max_record_bytes;
    uint64_t data_bytes; /* segment_bytes - header_bytes. */
    struct vsr_io_store_costs costs;
    uint64_t room;        /* The entries last reported to the core... */
    uint64_t client_room; /* ...and the new clients. */
    uint8_t room_given;   /* 1: the core has the first, and no STORE came since
                             (it takes each one off)... */
    uint8_t client_room_given; /* ...and the second. */
    uint8_t reserved_room[6];
    /* Logical state, as the segment header records it. */
    struct vsr_store_identity identity;
    bool identity_set;
    struct vsr_store_identity expected; /* The one the options name. */
    uint32_t refused;                   /* enum vsr_io_store_refusal */
    uint32_t damaged;                   /* enum vsr_io_store_damage */
    uint32_t aside_files;               /* The last whole listing's. */
    uint64_t aside[VSR_IO_STORE_ASIDE]; /* The last whole listing's. */
    uint64_t aside_suffix; /* Of the files this open renames; 0 before the
                              first. */
    uint32_t aside_stage;  /* Private stage of SETTING_ASIDE. */
    struct vsr_io_listing listing;
    struct vsr_hard_state hard;   /* epoch points into hard_region. */
    struct vsr_checkpoint anchor; /* id zero when none. */
    unsigned char *state_region;  /* Copies of hard.epoch and the anchor's
                                    epoch/manifest; sized from limits. */
    uint64_t log_begin;
    uint64_t log_end;
    uint64_t retained_begin;
    /* Past the last op an APPEND named again: below it the records of the ops
     * are in no order. */
    uint64_t again_end;
    uint64_t readable;    /* Last packed sequence. */
    uint64_t written;     /* Last sequence whose write completed, in order; a
                             failed flush takes it back to `flushed`. */
    uint64_t durable;     /* Last sequence acknowledged by SYNC; in replicated
                             mode, which has none, the last one on media. */
    uint64_t flushed;     /* Last sequence covered by a completed flush. */
    uint64_t reclaim;     /* RECLAIM floor: oldest revision still needed. */
    uint64_t reclaimed;   /* The part of it applied: a crash brings back
                             any revision from the sequence on media on,
                             so RECLAIM applies as far as that sequence
                             (decisions/freeing-floor). */
    uint64_t client_base; /* Client history covered by the current base. */
    uint64_t client_base_floor;   /* The client base as of the sequence
                                     on media: the floor's base term,
                                     while clients_sequence is above. */
    uint64_t client_base_pending; /* Revision that set client_base while
                                     above the media sequence; 0 none. */
    struct vsr_id client_base_id;
    uint64_t clients_sequence;  /* Last CLIENTS change applied. */
    uint64_t results_through;   /* The op through which the results are stored,
                                   in the log or in the checkpoint. */
    struct vsr_id last_capture; /* Snapshot whose offsets capture_offset
                                   holds. */
    uint64_t last_capture_sequence;
    uint64_t capture_floor; /* Lowest record a capture still reads; NONE. */
    uint64_t reindexed;     /* Sequence of the latest TRUNCATE, TRIM or
                               RESTORE: a CLIENT or REQUEST load naming an
                               older sequence completes with RETRY. */
    uint64_t restored;      /* Sequence of the latest RESTORE. */
    /* A RESTORE, or a PUBLISH of a snapshot neither the latest capture nor
     * the current base, is held before it is packed until its clients file
     * was loaded (decisions/joint-snapshot-ops; FULL role only): base_wanted reports it,
     * base_begin/record/end load it, base_resume packs it or fails it. */
    uint32_t base_state;  /* Private stage. */
    uint32_t base_failed; /* Private: whether the load of the clients file a
                             held transaction needs is made again. */
    uint32_t base_kind;   /* 1 when the held transaction is a RESTORE. */
    uint64_t base_op;
    struct vsr_id base_id;
    uint64_t base_sequence;
    int32_t base_slot; /* Registered file slot of the current base file,
                          kept open by the snapshot module, or -1: a CLIENT
                          load of a record at or below the client base
                          reads the file. */
    int32_t reserved_base;
    /* Segments. */
    struct vsr_io_segment *segments; /* [max_segments] */
    uint32_t slots;                  /* Allocated in the file. */
    uint32_t current;                /* Slot being filled or NONE. */
    uint64_t next_segment;
    uint64_t start_segment;
    uint32_t start_slot;
    uint32_t superblock_pending; /* 1 while a superblock write is out. */
    uint32_t superblock_next;    /* Copy (0 or 1) to write next. */
    uint32_t superblock_slot;
    uint64_t superblock_revision;
    uint64_t superblock_flushed;    /* The revision the last good flush
                                       covered. */
    uint64_t superblock_sent_floor; /* durable_floor of the last one issued. */
    uint32_t superblock_failed;     /* Private: whether that write goes out
                                       again, with the same bytes. */
    uint32_t reserved_superblock;
    /* Tail ring. */
    unsigned char *ring;
    uint64_t ring_size;         /* cache_bytes */
    uint64_t head;              /* Unwrapped offset of the next packed byte. */
    uint64_t file_head;         /* File offset of the next packed byte. */
    uint64_t issued;            /* Unwrapped offset up to which writes were
                                planned (block aligned). */
    uint64_t flushed_floor;     /* Unwrapped offset up to which a flush that
                                   succeeded covers every byte; FDATASYNC mode
                                   alone keeps it. Nothing above is
                                   overwritten. */
    uint64_t rewritten;         /* After a failed flush: the offset up to which
                                   all is written again before the next. */
    uint64_t retained_floor;    /* Oldest unwrapped byte still mirrored. */
    unsigned char *superblocks; /* Two blocks after the ring. */
    uint32_t region_index;      /* Executor region of the tail. */
    uint32_t extents_head;
    uint32_t extents_count;
    uint32_t extents_capacity;
    struct vsr_io_extent *extents;
    /* Write pipeline. */
    struct vsr_io_write *writes; /* [inflight_writes], issue order ring. */
    uint32_t writes_head;
    uint32_t writes_count;
    uint32_t flush_slot;       /* Outstanding fdatasync or NONE. */
    uint32_t flush_pending;    /* 1 when a flush must be issued; 2 when a
                                  SYNC asked for one and poll has yet to
                                  apply sync_delay_ns to it. */
    uint32_t freeing_flush;    /* FLUSHING slots, or the floor a completed
                                  superblock write carries, wait for a
                                  flush issued since: 1 one is wanted, 2
                                  one is out. */
    uint32_t flush_own;        /* 1 when the store wants a flush of its own
                                  (decisions/freeing-floor), issued without
                                  waiting for flush_target. */
    uint32_t flush_failed;     /* Private: whether the last flush failed. */
    uint32_t rewinding;        /* 1 from a failed flush until the writes out
                                  then completed: none is issued. */
    uint64_t flush_end;        /* What the flush out covers: the ring up to
                                  this offset... */
    uint64_t flush_revision;   /* ...and superblocks up to this revision. */
    uint64_t flush_target;     /* Sequence the pending flush must cover. */
    uint64_t flush_deadline;   /* sync_delay / flush_interval expiry. */
    uint64_t superblock_floor; /* durable_floor of the newest superblock. */
    uint64_t idle_deadline;    /* Idle superblock write: armed on the FLUSH
                                  deadline handle when durable passes
                                  superblock_floor, for flush_interval_ns
                                  (100 ms when zero); fires only if no
                                  record was packed meanwhile. */
    uint32_t packed_since_durable;
    int32_t error;           /* Negative errno that failed the store, or 0. */
    int32_t waiting;         /* Positive errno of the first of the waits, or
                               zero: what the status says. */
    uint32_t status_changed; /* 1 when what the status says of an open or of
                                `waiting` changed; the replica's poll turns it
                                into a STATUS op and clears it. */
    /* Delays before failed operations are made again, on the FLUSH deadline
     * handle. */
    struct vsr_io_store_delay waits[VSR_IO_STORE_WAITS];
    uint64_t open_records;     /* Records that succeeded since the open, or
                               since the creation last started. A creation's
                               listing isn't counted: its length changes as
                               files come and go, and the record that failed
                               would no longer be the same one. */
    uint64_t wait_record;      /* Of them, those before the one that failed. */
    uint32_t superblock_dirty; /* 1 when the superblock must be rewritten. */
    uint32_t growth;           /* Private stage of a slot growth. */
    uint32_t growth_failed;    /* Private: whether its FALLOCATE goes out
                                  again. */
    uint32_t growth_wanted;    /* 1 while the head STORE is held for a slot. */
    char *log_path;            /* "<path>/log"; NULL: too long. */
    char *tmp_path;            /* "<path>/log.tmp"; NULL: too long. */
    char *aside_from;          /* Path buffers of the RENAMEAT that sets a file
                                  aside: its name, or a stray's to unlink... */
    char *aside_to;            /* ...and the same with the suffix. */
    uint32_t creation;         /* Private stage of a creation. */
    /* Indexes. */
    struct vsr_io_op_ref *ops;       /* [max_entries] */
    struct vsr_io_version *versions; /* [max_entries] */
    uint32_t versions_count;
    uint32_t clients_capacity; /* Power of two > 2 * max_clients. */
    struct vsr_io_client *clients;
    uint32_t clients_count;     /* Live entries... */
    uint32_t clients_completed; /* ...and those with a completed record. */
    struct vsr_io_trim_event trims[VSR_IO_TRIM_HISTORY];
    uint32_t trims_head;
    uint32_t trims_count;
    /* Queues of core ops, in emission order. */
    struct vsr_io_pending_store *stores; /* [operations] ring */
    uint32_t stores_head;
    uint32_t stores_count;
    struct vsr_io_pending_sync *syncs; /* [operations] ring */
    uint32_t syncs_head;
    uint32_t syncs_count;
    struct vsr_io_pending_load *loads; /* [operations] ring */
    struct vsr_io_load_ref *load_refs; /* [operations * batch_entries] */
    uint32_t loads_head;
    uint32_t loads_count;
    uint32_t load_failed; /* Private: whether the next cold read goes out
                             again. */
    uint32_t cold_active; /* 1 while a cold read is in flight. */
    uint32_t cold_slab;   /* Its slab: released at its completion
                                     when no lease took it (the store was
                                     fenced meanwhile). */
    struct vsr_io_completion *completions; /* [3 * operations] ring */
    uint32_t completions_head;
    uint32_t completions_count;
    struct vsr_io_recovery recovery;
    /* The INSTALL of the recovered checkpoint before the row is delivered
     * (store-open.md, "The application's image"). */
    uint64_t open_op;       /* The RECOVERY load's id, kept for the run: the
                             INSTALL carries it. */
    uint32_t image_state;   /* Private stage. */
    int32_t image_status;   /* The application's answer, for the core's INSTALL
                             of... */
    struct vsr_id image_id; /* ...this checkpoint. */
    struct vsr_snapshot_task image_task; /* Its checkpoint is the anchor. */
    /* Pending file operations: opens, statx, fallocate, rename, and the
     * flushes of a new log and of the directory. */
    uint32_t file_slot;
    uint32_t file_op; /* Private enumeration of the step in flight. */
    uint64_t file_size;
    struct vsr_io_store_status stats;
};

/*
 * Layout checks and sizes. check applies the attach-time rules: block_bytes
 * a power of two >= 512; segment_bytes a nonzero multiple of block_bytes;
 * max_record_bytes (vsr_io_codec_record_limit) <= slab_bytes - 2 *
 * block_bytes and <= segment_bytes - header_bytes; cache_bytes a nonzero
 * multiple of block_bytes and >= write_behind_bytes + 2 * max_record_bytes +
 * 2 * header_bytes + block_bytes (decisions/tail-ring); segments >= 2,
 * max_segments >= segments; inflight_writes >= 1; max_entries >= batch_entries;
 * max_clients >= 1; the slots after a checkpoint, (segments - 1) * what a slot
 * takes for sure, hold an entry and what is kept back (decisions/log-room);
 * segment_bytes + 2 * block_bytes fits the executor's 32-bit lengths
 * and write_behind_bytes + max_record_bytes + block_bytes (the largest
 * single write) is at most 1 GiB (decisions/no-split-writes); the enums,
 * direct_io and the delays in range and the reserved bytes zero. Returns
 * OK, EINVAL (a malformed value) or ELIMIT (a capacity rule).
 */
int vsr_io_store_check(const struct vsr_io_store_options *options,
                       const struct vsr_limits *limits, uint32_t slab_bytes);
/* Bookkeeping bytes in the replica's metadata region and the tail region
 * (cache_bytes + 2 blocks, aligned to the block or 4 KiB, the larger). */
int vsr_io_store_size(const struct vsr_io_store_options *options,
                      const struct vsr_limits *limits, size_t *metadata_bytes,
                      size_t *metadata_alignment, size_t *tail_bytes,
                      size_t *tail_alignment);
/* `store` must be the `store` member of a vsr_io_replica, which init
 * records in store->replica. */
void vsr_io_store_init(struct vsr_io_store *store, void *metadata,
                       size_t metadata_size, void *tail, size_t tail_size,
                       const struct vsr_io_store_options *options,
                       const struct vsr_limits *limits, uint32_t region_index,
                       const char *path, int dir_fd);

/*
 * Starts the asynchronous open: RECOVER opens and recovers, NEW and JOIN
 * create (as log.tmp, named log once whole, decisions/log-created-aside). An
 * existing log is read under every mode. NEW and JOIN are refused over one with
 * records, and over an earlier store's other files
 * (decisions/stray-store-files); an empty one is NOT_FOUND and the store is
 * READY over it (decisions/recover-missing-log). RECOVER of a whole log unlinks
 * the clients files that the recovered checkpoint doesn't name. Under RECOVER a
 * missing or damaged log is NOT_FOUND once what is left of it is set aside
 * (store-open.md, "Setting a log aside"), and the store is READY when a new one
 * exists. `expected` is the
 * identity the replica's options name, copied. load_op is the core's RECOVERY
 * LOAD, whose completion carries the recovered row in a lease region, or the
 * status: REFUSED, with the reason in the store's status and nothing written
 * (store-open.md, "Refusals"), CORRUPT for damage under NEW and JOIN
 * (store-open.md, "Damage"), FAILED for an I/O error, CANCELLED when the
 * replica stops while the open waits. A shortage is waited out (store-open.md,
 * "Shortages and errors"). The recovery of a FULL replica with an anchor wants
 * its image installed through image_wanted, unless it is RETIRED, and then its
 * clients file through base_wanted, before it completes; `read` carries nothing
 * recovery needs and is ignored. */
void vsr_io_store_open(struct vsr_io_store *store, uint32_t start_mode,
                       const struct vsr_store_identity *expected,
                       uint64_t load_op, const struct vsr_store_read *read);

/*
 * The application's image of the recovered anchor (store-open.md, "The
 * application's image"). While image_wanted is true the recovery waits for the
 * engine to forward the SNAPSHOT_INSTALL that image_install fills in, under
 * the RECOVERY load's id. Its task and checkpoint are the store's and don't
 * change before image_done, which takes the caller's completion: CORRUPT and
 * NOT_FOUND set the log aside, any other status lets the open go on. It is
 * EINVAL when no INSTALL is out, or for a status the core refuses too.
 * image_owns is true for the RECOVERY load's id, which is the store's alone for
 * the whole run: the core must see no completion of the caller's with it.
 * image_answered takes the core's INSTALLs and APPLYs: for the first of them,
 * when it is the INSTALL of that checkpoint, it gives the status the application
 * already answered; every other one is the application's.
 */
bool vsr_io_store_image_wanted(const struct vsr_io_store *store);
void vsr_io_store_image_install(struct vsr_io_store *store, struct vsr_op *op);
bool vsr_io_store_image_owns(const struct vsr_io_store *store, uint64_t op);
int vsr_io_store_image_done(struct vsr_io_store *store, int32_t status);
bool vsr_io_store_image_answered(struct vsr_io_store *store,
                                 const struct vsr_op *op, int32_t *status);

/* The wait of an open after an operation that failed with the negative
 * errno `result` and is to be made again: `waiting` says so until `resumed`
 * reports a success past it, and `waiting()` is true while the delay runs,
 * 10 ms and then twice the one before up to 1 s. The store waits for its
 * own records; the snapshot module uses these for a range of the anchor's
 * clients file, whose read it makes again itself. */
void vsr_io_store_wait(struct vsr_io_store *store, int32_t result);
bool vsr_io_store_waiting(const struct vsr_io_store *store);
void vsr_io_store_resumed(struct vsr_io_store *store);

/* A clients file could not be written or synced, with the negative errno
 * `result`: when the reason can pass, the status says so as what the store
 * waits for until `worked` reports that one of that kind (WAIT_FILE_WRITE or
 * WAIT_FILE_SYNC) succeeded. Nothing is delayed: the core takes the snapshot
 * again. */
void vsr_io_store_file_failed(struct vsr_io_store *store,
                              enum vsr_io_store_wait_kind kind, int32_t result);
void vsr_io_store_file_worked(struct vsr_io_store *store,
                              enum vsr_io_store_wait_kind kind);

/* Core ops. Within one core update the engine calls load for every LOAD
 * first, then store for every STORE, then sync and reclaim
 * (decisions/one-client-record-version); a LOAD is answered against the current
 * indexes at once, never behind a held STORE. Each returns OK when accepted;
 * the completion is queued later through next_completion. EINVAL for a
 * malformed op or one the store's state refuses (a caller bug); a fenced
 * store completes every op FAILED instead. */
int vsr_io_store_load(struct vsr_io_store *store, uint64_t op,
                      const struct vsr_store_read *read);
int vsr_io_store_store(struct vsr_io_store *store, uint64_t op,
                       const struct vsr_store *transaction);
int vsr_io_store_sync(struct vsr_io_store *store, uint64_t op,
                      uint64_t sequence);
int vsr_io_store_reclaim(struct vsr_io_store *store, uint64_t op,
                         uint64_t oldest);
/* A LOAD completion carries the engine lease index holding the vsr_loaded
 * graph (an empty result too) and the slab with the records it points
 * into, copied from the ring or read from the file, which the lease holds;
 * RELEASE is the engine's alone (decisions/hot-load-copies). */
/* Drains queued completions in order; false when none. */
bool vsr_io_store_next_completion(struct vsr_io_store *store,
                                  struct vsr_io_completion *out);

/*
 * What the store still takes beyond every STORE it accepted, held ones
 * included, for the core's ROOM and CLIENT_ROOM events (decisions/log-room,
 * decisions/core-admits-clients). entry_room is 0 until the store is READY, and
 * UINT64_MAX once it is fenced: the core then learns it from the next STORE
 * instead of waiting for room. client_room is false while there is no number:
 * until READY, when fenced, and while a STORE with entries is held, whose
 * clients the core has counted itself.
 */
uint64_t vsr_io_store_entry_room(const struct vsr_io_store *store);
bool vsr_io_store_client_room(const struct vsr_io_store *store, uint64_t *room);

/*
 * Capture support. snapshot copies the completed record of every entry
 * into `out` (id, number, op, record location; `capacity` should hold
 * max_clients, the count is returned regardless; a record only the base
 * file holds, because it never was in this log or because its slot was
 * freed under the base, has sequence 0 and the file offset), resets every
 * entry's capture_offset and sets capture_floor so their segments stay; the
 * snapshot module reads result bytes hot or cold, calls capture_offset
 * with each entry's offset in the file it writes and, at the end,
 * capture_end with the snapshot id and the sequence captured (a zero id
 * only clears the floor: an abandoned capture). base_set makes snapshot
 * `id` the client base at `sequence`: entries point at the file through
 * the latest capture's offsets when `id` is its id, else through the
 * records base_record staged and no file application used yet, and
 * client_base is `sequence` lowered below the record of any entry the
 * file does not cover. A PUBLISH of the latest capture applies the same
 * itself; only the unit tests call base_set.
 */
struct vsr_io_client_snapshot {
    struct vsr_id id;
    struct vsr_io_client_version record;
};

uint32_t vsr_io_store_snapshot_clients(struct vsr_io_store *store,
                                       struct vsr_io_client_snapshot *out,
                                       uint32_t capacity);
void vsr_io_store_capture_offset(struct vsr_io_store *store,
                                 struct vsr_id client, uint64_t offset);
void vsr_io_store_capture_end(struct vsr_io_store *store, struct vsr_id id,
                              uint64_t sequence);
void vsr_io_store_base_set(struct vsr_io_store *store, struct vsr_id id,
                           uint64_t sequence);
/* A base file load, by the snapshot module: base_begin, then base_record
 * per file record, then base_end. base_record compares request numbers (an
 * equal one must name the same op, else EINVAL; a lower one is ignored) and
 * stages the record in the client's entry, where no LOAD or capture sees it.
 * A client only the file holds takes its entry at once (ELIMIT past two
 * histories of max_clients), which no prune deletes. Applying the file makes
 * it the base and gives each entry with a lower number the file's record,
 * sequence 0 (decisions/base-files): once base_resume packs the RESTORE or PUBLISH held
 * for it (below), otherwise (recovery) at base_end, as base_set. base_begin
 * drops what an earlier load staged. Zero ids or numbers and a file_offset
 * of UINT64_MAX are EINVAL. */
void vsr_io_store_base_begin(struct vsr_io_store *store);
int vsr_io_store_base_record(struct vsr_io_store *store,
                             const struct vsr_io_wire_client_record *record,
                             uint64_t file_offset);
void vsr_io_store_base_end(struct vsr_io_store *store, struct vsr_id id,
                           uint64_t sequence);
/* The RESTORE, or PUBLISH of a snapshot that is neither the latest
 * capture nor the current base, held before packing until its clients
 * file is read (decisions/joint-snapshot-ops; FULL role only): true while one
 * waits for the snapshot module to start the load, with its id and the
 * transaction's sequence. base_resume(OK) packs it, which merges the file
 * into the table; a RESTORE also drops the entries the file lacks and rebuilds
 * the retained index. RETRY says that the file
 * could not be read for a reason that can pass, the errno in the module's
 * `error`: base_wanted asks for it again, from its start, after a delay (the
 * open's for a recovery's load). Any other status fails the transaction with
 * that status and fences the store. REFUSED ends a recovery as a refusal and counts as FAILED
 * for a held transaction. store_refuse gives the status of checksummed content
 * that needs more than a limit: REFUSED during a recovery, whose first
 * `refusal` (enum vsr_io_store_refusal) the status then names, FAILED
 * otherwise. */
bool vsr_io_store_base_wanted(const struct vsr_io_store *store,
                              struct vsr_id *id, uint64_t *sequence);
void vsr_io_store_base_resume(struct vsr_io_store *store, int32_t status);
int32_t vsr_io_store_refuse(struct vsr_io_store *store, uint32_t refusal);

/*
 * Record access for LOAD results and the capture writer: locates the bytes
 * of a record; hot when the ring still holds them (a cursor over the ring,
 * valid until the next STORE packs), cold when it is not (the caller reads
 * the file itself). Records are never split across a ring wrap, so a hot
 * record is one piece. The store's hot LOADs copy through it.
 */
bool vsr_io_store_hot(const struct vsr_io_store *store, uint64_t offset,
                      uint32_t length, struct vsr_io_piece *piece);

/* Floors and freeing (store-format.md, "Freeing"): the floor is the lowest
 * sequence any reader still needs; free_segments frees every SEALED slot whose
 * records are all below it and completely written, marks the freed slots
 * FREEING until the superblock naming the new start segment completed, and
 * never frees a slot a queued load of the log, hot or cold, reads from. Every
 * poll calls it, since the end of a load, a capture or a write may free one. */
uint64_t vsr_io_store_free_floor(const struct vsr_io_store *store);
void vsr_io_store_free_segments(struct vsr_io_store *store);

/* Poll: the delays before failed operations are made again (deadline kind
 * FLUSH), which a stopping replica cuts short; due flush interval or sync
 * delay (deadline kinds FLUSH, SYNC), the idle superblock write, held STOREs
 * and SYNCs that can now proceed, queued loads a lease can now answer.
 * Prepare: file setup, header writes, record writes, superblock writes,
 * flushes, cold reads, recovery reads. Complete: dispatch by slot kind. */
void vsr_io_store_poll(struct vsr_io *io, uint32_t replica, uint64_t now);
void vsr_io_store_prepare(struct vsr_io *io, uint32_t replica,
                          struct vsr_io_sqe *sqes, uint32_t capacity,
                          uint32_t *count);
void vsr_io_store_complete(struct vsr_io *io, uint32_t replica, uint32_t slot,
                           const struct vsr_io_cqe *cqe);
uint64_t vsr_io_store_deadline(const struct vsr_io_store *store);

/* Detach: EBUSY while a write, a flush, a superblock write, a file
 * operation, a cold read or a recovery read is in flight; otherwise releases
 * a recovery slab, forgets the log's and the directory's slots, which the
 * caller read before and clears, and marks the store closed. Queued ops are
 * dropped without a completion. */
int vsr_io_store_close(struct vsr_io_store *store);
void vsr_io_store_status(const struct vsr_io_store *store,
                         struct vsr_io_store_status *status);

/* Whether `sequence` is on media, so that no crash brings back an older
 * revision: VSR_IO_OK once it is, VSR_IO_RETRY while it is not yet, and
 * VSR_IO_FAILED when it never will be, since the store is fenced and writes no
 * more. UINT64_MAX is never on
 * media: it asks whether the store still writes. */
int32_t vsr_io_store_media(const struct vsr_io_store *store, uint64_t sequence);

#endif /* VSR_IO_STORE_H */
