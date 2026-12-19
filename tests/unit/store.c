/* The GNU declarations (O_DIRECT, AT_FDCWD) precede every system header. */
#define _GNU_SOURCE
#include "config.h"

#include "io/codec.h"
#include "io/crc32c.h"
#include "io/engine.h"
#include "io/store.h"
#include "lib/check.h"
#include "shapes.h"
#include "vsr-io.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*
 * Store unit test: layout checks, creating and opening a store, packing
 * into the tail ring, extents and the wrap, the write pipeline (write-behind
 * holds, SYNC after every earlier write and the flush, the
 * never-rewrite rule, write errors), segment sealing and growth, the
 * superblock writes, status and close; the indexes and the client table,
 * LOADs, RECLAIM, the freeing floor and segment freeing, captures and base
 * files; recovery, after crashes with torn and lost writes included; and
 * the operations of an open that fail, the waits and the stop in them; and
 * a damaged log set aside.
 *
 * The store is driven directly: a struct vsr_io built by vsr_io_init over
 * a fake executor supplies the pool, the slot table and the deadline set;
 * replica 0 is set up by hand, as the engine's attach does. The
 * harness collects the SQEs vsr_io_store_prepare emits and applies them,
 * in any order the test chooses, to an in-memory DISK MODEL: a byte array
 * that honours the file operations, checks O_DIRECT alignment and the
 * registered regions, asserts that a segment block is never written twice
 * (decisions/blocks-never-rewritten), and can tear a write at a block boundary
 * and lose it, for the recovery tests. It holds the directory's names and
 * which of them are on media, for the creation's and those that set a log
 * aside, and can fail one record of an open any number of times in a row.
 */

#define PAGE 4096u
/* A record at the caps fits one slab after two blocks of alignment. */
#define SLAB_BYTES (2u * PAGE)
#define NONE UINT32_MAX
#define SLABS 32u
#define OWNER 0x5Au
#define FILE_SLOT_BASE 100u
#define BASE_SLOT                                                              \
    109 /* The base file's slot, as the snapshot module holds it. */
#define REGION_BASE 5u
#define TAIL_REGION (REGION_BASE + 1u)
#define GROUP 3u
#define REPLICA 0u
#define REGIONS 8u
#define BLOCK UINT64_C(512)
#define ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define DISK_BYTES (1u << 20)
#define DISK_BLOCKS (DISK_BYTES / 512u)
#define PENDING_MAX 64u
#define TXN_MAX 1024u
#define DIRECTORY "store-dir"
/* Deadline handles of replica 0: LINK (4) + DIAL (4) + CORE (2) = 10. */
#define DEADLINE_FLUSH 10u
#define DEADLINE_SYNC 12u

static _Alignas(4096) unsigned char metadata[1u << 20];
static _Alignas(4096) unsigned char payload[SLABS * SLAB_BYTES];
static _Alignas(4096) unsigned char store_metadata[1u << 20];
static _Alignas(4096) unsigned char tail_memory[1u << 20];
/* Replica 0's lease table, as the engine's attach sets it up. */
#define LEASE_BYTES 16384u
static struct vsr_io_lease leases[REGIONS];
static _Alignas(16) unsigned char lease_memory[REGIONS * LEASE_BYTES];
static unsigned char disk_image[DISK_BYTES];

/* operations, input_leases, pending_requests, pending_reads, transfers,
 * log_cache_entries, client_cache_entries, batch_entries, work_per_step,
 * command_bytes, result_bytes, manifest_bytes, message_bytes,
 * pinned_payload_bytes. */
#define DEFAULT_LIMITS {16, 4, 4, 4, 2, 16, 8, 4, 16, 256, 64, 64, 1024, 1024}
static const struct vsr_limits default_limits = DEFAULT_LIMITS;
/* The limits of the test running: the defaults, but for a test that needs
 * records of a third of a slab, which sets them and the RUN macro resets. */
static struct vsr_limits limits = DEFAULT_LIMITS;

/* The longest body txn_entries builds. */
#define BODY_MAX 768u

/* -------------------------------------------------------------------------
 * Disk model
 * ---------------------------------------------------------------------- */

/* Names a record of an open, so that the same one is known when it is made
 * again: `detail` is the offset of a READ, WRITE, FALLOCATE or GETDENTS, the file of an
 * OPENAT, and for an FSYNC the file and what it follows. */
struct record {
    uint8_t opcode;
    uint64_t detail;
};

/* The next `times` completions of `record` carry `result`, the disk
 * untouched. */
struct record_fault {
    struct record record;
    uint32_t times;
    int32_t result;
};

#define DISK_FAULTS 2u
#define DISK_FILES 640u
#define DISK_NAME 64u

/* An entry of the directory beside `log` and `log.tmp`, with the name on
 * media. A file is the same one while it has an entry: `content` stands for
 * its bytes, and is the image of a log set aside. */
struct disk_file {
    char name[DISK_NAME];  /* Empty: unlinked, and not yet on media. */
    char media[DISK_NAME]; /* "log" until the rename is on media. */
    uint8_t type;          /* DT_* */
    uint8_t is_log;        /* content indexes aside_images. */
    uint32_t content;
    uint64_t size;
};

struct disk {
    uint64_t size; /* Allocated bytes of the image. */
    /* The directory: the names it shows, and those on media, which a crash
     * is sure to keep. The image is the content of `log`, or of `log.tmp`
     * while there is no `log`. */
    bool exists; /* `log` */
    bool tmp;    /* `log.tmp` */
    bool exists_media;
    bool tmp_media;
    uint64_t size_media; /* The size the last full FSYNC covered. */
    int32_t dir_slot;    /* Registered slot of the directory, or -1. */
    uint32_t dir_flushes;
    int32_t slot;    /* Registered slot holding the image, or -1. */
    uint32_t flags;  /* Open flags. */
    uint32_t writes; /* Applied WRITEs of every kind. */
    uint32_t flushes;
    uint32_t fallocates;
    uint32_t reads;
    uint32_t stats;     /* STATX calls. */
    uint64_t base_size; /* The base file image (base_image). */
    int32_t base_slot;
    uint8_t once[DISK_BLOCKS];    /* A segment block written already. */
    uint8_t dirty[DISK_BLOCKS];   /* Written since the last flush. */
    uint8_t covered[DISK_BLOCKS]; /* Of them, before the one out was issued:
                                     the only ones it is sure to cover. */
    /* A block of a write that failed, or that a failed flush may have lost:
     * it may be written again, with the bytes of disk_written alone. */
    uint8_t again[DISK_BLOCKS];
    uint8_t lost[DISK_BLOCKS]; /* Dropped by a failed flush, and not written
                                  again: no flush may succeed over it. */
    uint64_t revisions[2]; /* Of the superblock last written to each copy. */
    bool flush_failed;     /* No flush succeeded since one failed. */
    /* The next `fail_times` operations of this opcode end with
     * `fail_result`, or 8 bytes short when it is 0. The bits choose, in turn,
     * the blocks that a failed flush spares and how much of a failed write
     * persists; 0 spares and persists nothing. */
    uint32_t fail_times;
    int32_t fail_result;
    uint32_t fail_bits;
    uint8_t fail_opcode;
    uint32_t failed_writes;
    uint32_t failed_flushes;
    /* Faults: the next WRITE persists only `tear_blocks` blocks and its
     * completion is lost (a crash); `fail_write` makes it complete with
     * that errno instead. */
    uint32_t tear_armed;
    uint32_t tear_blocks;
    int32_t fail_write;
    int32_t fail_flush;
    int32_t fail_read;   /* The next READ completes with this errno. */
    uint32_t short_read; /* The next READ returns only this many bytes. */
    uint32_t flip_armed; /* The next READ of the log covering flip_offset
                            returns that byte inverted (a transient error
                            the re-read of decisions/durable-floor gets
                            past). */
    uint64_t flip_offset;
    struct record_fault faults[DISK_FAULTS];
    struct disk_file files[DISK_FILES];
    uint32_t files_count;
    int32_t image_status;  /* What INSTALL of a recovered anchor gives. */
    uint32_t list_entries; /* Most entries a GETDENTS returns; 0 no limit. */
    uint32_t listings;
    uint32_t renames;         /* Files set aside by this start... */
    uint32_t renames_flushed; /* ...and those an FSYNC followed. */
    char suffix[DISK_NAME];   /* Theirs. */
    uint32_t unlinks;         /* Files this start unlinked. */
    uint32_t full_at;         /* A FALLOCATE ends ENOSPC while the directory
                                 holds as many files set aside; 0 never. */
    uint32_t full_rounds;     /* How often it did. */
};

static struct disk disk;
static bool disk_trace; /* The walk's trace: every WRITE and FSYNC. */
static unsigned char base_image[65536];
/* The image as of the last flush: what a crash is sure to keep. */
static unsigned char disk_flushed[DISK_BYTES];
/* The bytes last sent to each block of a segment. */
static unsigned char disk_written[DISK_BYTES];

/* The logs set aside. */
#define ASIDE_IMAGES 4u
static unsigned char aside_images[ASIDE_IMAGES][DISK_BYTES];

static struct disk_file *disk_find(const char *name)
{
    for (uint32_t i = 0; i < disk.files_count; ++i) {
        if (strcmp(disk.files[i].name, name) == 0) {
            return &disk.files[i];
        }
    }
    return NULL;
}

/* A file of this content, its name on media. */
static void disk_add(const char *name, uint8_t type, uint32_t content)
{
    struct disk_file *file = &disk.files[disk.files_count];

    CHECK(disk.files_count < DISK_FILES && disk_find(name) == NULL);
    memset(file, 0, sizeof(*file));
    CHECK(strlen(name) < DISK_NAME);
    memcpy(file->name, name, strlen(name));
    memcpy(file->media, name, strlen(name));
    file->type = type;
    file->content = content;
    disk.files_count++;
}

/* Removes a file behind the store's back, for good. */
static void disk_unlink(const char *name)
{
    struct disk_file *file = disk_find(name);

    CHECK(file != NULL);
    *file = disk.files[--disk.files_count];
}

/* Whether `name` is `stem` with a suffix: 16 lowercase hexadecimal digits,
 * not all zero. */
static bool suffixed(const char *name, size_t stem)
{
    bool zero = true;

    if (strlen(name) != stem + 17 || name[stem] != '.') {
        return false;
    }
    for (size_t i = stem + 1; i < stem + 17; ++i) {
        if (strchr("0123456789abcdef", name[i]) == NULL) {
            return false;
        }
        zero = zero && name[i] == '0';
    }
    return !zero;
}

/* `clients-` and 32 lowercase hexadecimal digits. */
static bool clients_stem(const char *name)
{
    return strncmp(name, "clients-", 8) == 0 &&
           strspn(name + 8, "0123456789abcdef") == 32;
}

static bool file_aside(const struct disk_file *file)
{
    return file->type != DT_DIR &&
           ((strncmp(file->name, "log", 3) == 0 && suffixed(file->name, 3)) ||
            (clients_stem(file->name) && suffixed(file->name, 40)));
}

static bool file_clients(const struct disk_file *file)
{
    return file->type != DT_DIR && clients_stem(file->name) &&
           file->name[40] == '\0';
}

static uint32_t disk_count(bool (*counts)(const struct disk_file *))
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < disk.files_count; ++i) {
        count += counts(&disk.files[i]) ? 1 : 0;
    }
    return count;
}

static void disk_reset(void)
{
    memset(&disk, 0, sizeof(disk));
    memset(disk_image, 0, sizeof(disk_image));
    memset(disk_flushed, 0, sizeof(disk_flushed));
    memset(disk_written, 0, sizeof(disk_written));
    disk.slot = -1;
    disk.dir_slot = -1;
    disk.base_slot = -1;
}

/* The process dies and the page cache keeps what it wrote: only the
 * registered slots go. */
static void disk_process_crash(void)
{
    disk.slot = -1;
    disk.dir_slot = -1;
    disk.flags = 0;
    disk.base_slot = -1;
    disk.listings = 0;
    disk.renames = 0;
    disk.renames_flushed = 0;
    memset(disk.suffix, 0, sizeof(disk.suffix));
    disk.unlinks = 0;
}

/* Drops the entries of the files unlinked. */
static void disk_forget_unlinked(void)
{
    for (uint32_t i = 0; i < disk.files_count;) {
        if (disk.files[i].name[0] == '\0') {
            disk.files[i] = disk.files[--disk.files_count];
        } else {
            ++i;
        }
    }
}

/* A crash: the instance is abandoned (the next harness_open_keep starts
 * a fresh one over the same image), every block persists, or only the
 * flushed ones when `lose_dirty` (an unflushed block reverts to its
 * content as of the last flush; O_DSYNC writes count as flushed). The
 * names and the size persist (disk_crash_names loses them). */
static void disk_crash(bool lose_dirty)
{
    if (lose_dirty) {
        for (uint64_t at = 0; at < DISK_BLOCKS; ++at) {
            if (disk.dirty[at] != 0) {
                memcpy(disk_image + at * BLOCK, disk_flushed + at * BLOCK,
                       BLOCK);
            }
        }
    }
    memset(disk.dirty, 0, sizeof(disk.dirty));
    memset(disk.again, 0, sizeof(disk.again));
    memset(disk.lost, 0, sizeof(disk.lost));
    disk.flush_failed = false;
    disk_process_crash();
    disk.writes = 0;
    disk.flushes = 0;
    disk.dir_flushes = 0;
    disk.fallocates = 0;
    disk.reads = 0;
    disk.stats = 0;
    disk.tear_armed = 0;
    disk.fail_write = 0;
    disk.fail_flush = 0;
    disk.fail_read = 0;
    disk.short_read = 0;
    disk.flip_armed = 0;
    memset(disk.faults, 0, sizeof(disk.faults));
    disk.fail_times = 0;
    disk.fail_bits = 0;
}

/* Which names a crash keeps that no FSYNC of the directory covered. */
enum names { NAMES_LOST, NAMES_KEPT, NAMES_LOG_LOST, NAMES_LOG_KEPT };

/* A crash that loses every block and size no FSYNC of the file covered,
 * and name changes no FSYNC of the directory did: a file system may keep a
 * rename and lose what the file held, and keep one and lose another. */
static void disk_crash_names(enum names names)
{
    disk_crash(true);
    disk.size = disk.size_media;
    if (names != NAMES_KEPT) {
        disk.exists = disk.exists_media;
        disk.tmp = disk.tmp_media;
    }
    for (uint32_t i = 0; i < disk.files_count; ++i) {
        struct disk_file *file = &disk.files[i];
        bool keeps =
            names == NAMES_KEPT ||
            names == (file->is_log != 0 ? NAMES_LOG_KEPT : NAMES_LOG_LOST);

        if (!keeps && strcmp(file->media, "log") == 0) {
            memcpy(disk_image, aside_images[file->content], DISK_BYTES);
            memcpy(disk_flushed, disk_image, DISK_BYTES);
            disk.size = disk.size_media = file->size;
            disk.exists = true;
            disk.files[i--] = disk.files[--disk.files_count];
            continue;
        }
        if (keeps && strcmp(file->media, "log") == 0) {
            disk.exists = false;
        }
        memcpy(keeps ? file->media : file->name,
               keeps ? file->name : file->media, DISK_NAME);
    }
    disk_forget_unlinked();
    disk.exists_media = disk.exists;
    disk.tmp_media = disk.tmp;
}

/* One block written since the last flush did not persist. */
static void disk_lose_block(uint64_t at)
{
    if (disk_trace) {
        fprintf(stderr, "disk: lose block %" PRIu64 "\n", at);
    }
    CHECK(disk.dirty[at] != 0);
    memcpy(disk_image + at * BLOCK, disk_flushed + at * BLOCK, BLOCK);
    disk.dirty[at] = 0;
}

/* A freed slot may be rewritten: the model forgets its blocks when the
 * store has freed the slot, which the tests do only for such a slot. */
static void disk_forget_slot(uint64_t offset, uint64_t segment_bytes)
{
    memset(disk.once + offset / BLOCK, 0, segment_bytes / BLOCK);
    memset(disk.again + offset / BLOCK, 0, segment_bytes / BLOCK);
    memset(disk.lost + offset / BLOCK, 0, segment_bytes / BLOCK);
}

/* The next of the fault's choices. */
static uint32_t disk_fail_bits(void)
{
    uint32_t bits = disk.fail_bits;

    bits ^= bits << 13;
    bits ^= bits >> 17;
    bits ^= bits << 5;
    disk.fail_bits = bits;
    return bits >> 8;
}

/* A superblock went to copy `at`: the other one needn't be written again when
 * it is older. */
static void disk_supersede(const unsigned char *bytes, uint64_t at)
{
    struct vsr_io_wire_superblock written;

    CHECK(vsr_io_codec_get_superblock(bytes, BLOCK, &written) == VSR_OK);
    disk.revisions[at] = written.revision;
    if (disk.revisions[1 - at] < written.revision) {
        disk.lost[1 - at] = 0;
    }
}

/* A flush failed. As Linux does, the disk drops what it was to cover, and
 * takes the blocks for clean: the next flush succeeds and says nothing of
 * them. fail_bits may spare some. */
static void disk_fail_flush(void)
{
    for (uint64_t at = 0; at < DISK_BLOCKS; ++at) {
        if (disk.dirty[at] != 0) {
            disk.again[at] = 1;
            if ((disk_fail_bits() & 1) == 0) {
                disk_lose_block(at);
                disk.lost[at] = 1;
            }
        }
    }
    disk.flush_failed = true;
    disk.failed_flushes++;
}

/* A write failed, whatever of it persisted: it may come again, the same. */
static void disk_fail_write(const struct vsr_io_sqe *sqe)
{
    disk.failed_writes++;
    if (sqe->offset < 2 * BLOCK) {
        return;
    }
    CHECK(sqe->offset % BLOCK == 0 && sqe->length % BLOCK == 0);
    for (uint64_t b = 0; b < sqe->length / BLOCK; ++b) {
        uint64_t at = sqe->offset / BLOCK + b;
        const unsigned char *bytes =
            (const unsigned char *)sqe->addr + b * BLOCK;

        CHECK(disk.once[at] == 0 ||
              (disk.again[at] != 0 &&
               memcmp(disk_written + at * BLOCK, bytes, BLOCK) == 0));
        disk.once[at] = 1;
        disk.again[at] = 1;
        memcpy(disk_written + at * BLOCK, bytes, BLOCK);
    }
}

/* -------------------------------------------------------------------------
 * Fake executor: the store never calls it; the engine registers the pool.
 * ---------------------------------------------------------------------- */

struct fake {
    uint64_t now;
    uint32_t randoms;
};

static struct fake fake;
static uint32_t starts;

static uint64_t fake_now(void *ctx)
{
    return ((struct fake *)ctx)->now;
}

static void fake_random(void *ctx, void *bytes, size_t size)
{
    struct fake *f = ctx;
    unsigned char *out = bytes;

    f->randoms++;
    for (size_t i = 0; i < size; ++i) {
        out[i] = (unsigned char)(i * 13u + (size_t)f->randoms * 7u + 1u);
    }
}

static int fake_submit_and_wait(void *ctx, const struct vsr_io_sqe *sqes,
                                uint32_t count, uint32_t *taken, uint32_t want,
                                uint64_t min_wait_ns, uint64_t deadline_ns)
{
    (void)ctx;
    (void)sqes;
    if (taken != NULL) {
        *taken = count; /* Takes every record. */
    }
    (void)want;
    (void)min_wait_ns;
    (void)deadline_ns;
    return 0;
}

static uint32_t fake_reap(void *ctx, struct vsr_io_cqe *cqes, uint32_t capacity)
{
    (void)ctx;
    (void)cqes;
    (void)capacity;
    return 0;
}

static int fake_register_files(void *ctx, uint32_t slots)
{
    (void)ctx;
    (void)slots;
    return 0;
}

static int fake_update_file(void *ctx, uint32_t slot, int fd)
{
    (void)ctx;
    (void)slot;
    (void)fd;
    return 0;
}

static int fake_register_buffers(void *ctx, uint32_t regions)
{
    (void)ctx;
    (void)regions;
    return 0;
}

static int fake_update_buffer(void *ctx, uint32_t index,
                              const struct vsr_io_region *region)
{
    (void)ctx;
    (void)index;
    (void)region;
    return 0;
}

static int fake_buffer_ring(void *ctx, uint16_t group, uint32_t entries,
                            uint32_t flags, const struct vsr_io_region *memory)
{
    (void)ctx;
    (void)group;
    (void)entries;
    (void)flags;
    (void)memory;
    return 0;
}

static int fake_provide(void *ctx, uint16_t group,
                        const struct vsr_io_buffer *buffers, uint32_t count)
{
    (void)ctx;
    (void)group;
    (void)buffers;
    (void)count;
    return 0;
}

static void fake_wake(void *ctx)
{
    (void)ctx;
}

static const struct vsr_io_executor_ops fake_ops = {
    .now = fake_now,
    .random = fake_random,
    .submit_and_wait = fake_submit_and_wait,
    .reap = fake_reap,
    .register_files = fake_register_files,
    .update_file = fake_update_file,
    .register_buffers = fake_register_buffers,
    .update_buffer = fake_update_buffer,
    .buffer_ring = fake_buffer_ring,
    .provide = fake_provide,
    .wake = fake_wake,
};

/* -------------------------------------------------------------------------
 * Harness: the engine tables, one replica, the pending SQEs
 * ---------------------------------------------------------------------- */

struct config {
    uint64_t segment_bytes;
    uint64_t cache_bytes;
    uint64_t write_behind_bytes;
    uint64_t sync_delay_ns;
    uint64_t flush_interval_ns;
    uint32_t segments;
    uint32_t max_segments;
    uint32_t inflight_writes;
    uint32_t max_entries;
    uint32_t max_clients;
    uint8_t sync_mode;
    uint8_t direct_io;
    uint32_t durability;
    uint32_t block_bytes;
    struct vsr_store_identity identity; /* The one the options name. */
};

struct pending {
    struct vsr_io_sqe sqe;
    uint32_t state; /* 0 free, 1 pending, 2 done. */
};

struct harness {
    struct vsr_io *io;
    struct vsr_io_replica *replica;
    struct vsr_io_store *store;
    struct vsr_io_store_options options;
    struct vsr_store_identity identity;
    struct pending pending[PENDING_MAX];
    uint32_t pending_count;
    uint64_t now;
    uint64_t next_op;
    uint64_t header_bytes;
    uint64_t max_record;
    size_t tail_bytes;
    uint32_t images; /* INSTALLs of a recovered anchor. */
    bool lost;       /* A completion that never arrives. */
};

static struct harness h;

static void txns_reset(void);
static const struct vsr_io_op_ref *op_ref(uint64_t op);
static uint64_t slot_offset(uint32_t slot);
static struct config plain_config(void);

static uint64_t round_up(uint64_t value, uint64_t multiple)
{
    return (value + multiple - 1) / multiple * multiple;
}

static struct vsr_io_options engine_options(void)
{
    struct vsr_io_options options;
    struct vsr_io_limits *l = &options.limits;

    memset(&options, 0, sizeof(options));
    options.executor.ops = &fake_ops;
    options.executor.ctx = &fake;
    options.node = 7;
    options.handshake = VSR_IO_HANDSHAKE_TRUSTED;
    l->replicas = 2;
    l->nodes = 4;
    l->authorizations = 8;
    l->links = 4;
    l->link_queue = 4;
    l->streams = 2;
    l->stream_window = 2;
    l->events = 8;
    l->ops = 6;
    l->batch = 16;
    l->slabs = SLABS;
    l->slab_bytes = SLAB_BYTES;
    l->caller_slabs = 0;
    l->file_slots = 12;
    l->buffer_regions = 3;
    options.file_slot_base = FILE_SLOT_BASE;
    options.buffer_region_base = REGION_BASE;
    options.buffer_group = GROUP;
    options.owner = OWNER;
    options.nodelay = 1;
    options.connect_backoff_ns = 1000000;
    options.handshake_timeout_ns = 1000000000;
    options.send_coalesce_bytes = 65536;
    options.zero_copy_bytes = 4096;
    options.stream_chunk_bytes = PAGE - 40;
    return options;
}

static struct vsr_io_store_options store_options(const struct config *c)
{
    struct vsr_io_store_options o;

    memset(&o, 0, sizeof(o));
    o.block_bytes = c->block_bytes;
    o.segments = c->segments;
    o.max_segments = c->max_segments;
    o.max_entries = c->max_entries;
    o.max_clients = c->max_clients;
    o.inflight_writes = c->inflight_writes;
    o.segment_bytes = c->segment_bytes;
    o.sync_delay_ns = c->sync_delay_ns;
    o.flush_interval_ns = c->flush_interval_ns;
    o.write_behind_bytes = c->write_behind_bytes;
    o.cache_bytes = c->cache_bytes;
    o.direct_io = c->direct_io;
    o.sync_mode = c->sync_mode;
    return o;
}

/* The derived sizes every configuration is built around. */
static void derive(uint64_t *header_bytes, uint64_t *max_record)
{
    size_t segment_limit = 0;

    CHECK(vsr_io_codec_record_limit(&limits, max_record) == VSR_OK);
    CHECK(vsr_io_codec_segment_limit(&limits, &segment_limit) == VSR_OK);
    *header_bytes = round_up(segment_limit, BLOCK);
}

/* A configuration whose segments hold a few records and whose ring the
 * check rule just admits: the tests then shrink or grow one knob. */
static struct config base_config(void)
{
    struct config c;
    uint64_t header_bytes;
    uint64_t max_record;

    derive(&header_bytes, &max_record);
    memset(&c, 0, sizeof(c));
    c.segment_bytes = round_up(header_bytes + 4 * max_record, BLOCK);
    c.write_behind_bytes = 4 * BLOCK;
    c.cache_bytes = round_up(c.write_behind_bytes + 2 * max_record +
                                 2 * header_bytes + BLOCK,
                             BLOCK);
    c.segments = 2;
    c.max_segments = 2;
    c.inflight_writes = 2;
    c.max_entries = 4096; /* The write tests never reclaim. */
    c.max_clients = 8;
    c.sync_mode = VSR_IO_SYNC_FDATASYNC;
    c.direct_io = 1;
    c.durability = VSR_DURABLE;
    c.block_bytes = (uint32_t)BLOCK;
    c.identity.cluster.hi = 0x77; /* As txn_identity writes it. */
    c.identity.cluster.lo = 0x99;
    c.identity.replica = 3;
    c.identity.durability = VSR_DURABLE;
    return c;
}

/* The attach's rules but for the number of slots (decisions/log-room): the
 * cases here drive the store without a core that obeys its room, and most need
 * slots to run out soon. */
static void check_options(const struct vsr_io_store_options *options)
{
    struct vsr_io_store_options many = *options;

    many.segments = many.max_segments = 256;
    CHECK(options->segments >= 2 && options->max_segments >= options->segments);
    CHECK(vsr_io_store_check(&many, &limits, SLAB_BYTES) == VSR_OK);
}

/* A fresh instance over the engine tables; `keep` leaves the disk image
 * and the transaction table as they are (a restart after a crash). */
static void harness_open_keep(const struct config *c, bool keep)
{
    struct vsr_io_options options = engine_options();
    struct vsr_io_layout layout;
    struct vsr_io_region region;
    struct vsr_io_region pool;
    size_t bytes = 0;
    size_t alignment = 0;
    size_t tail_alignment = 0;

    memset(&h, 0, sizeof(h));
    memset(&fake, 0, sizeof(fake));
    fake.randoms = ++starts; /* No start draws what another one did. */
    if (!keep) {
        txns_reset();
        disk_reset();
    }
    h.now = 1000;
    h.next_op = 1;
    derive(&h.header_bytes, &h.max_record);
    h.header_bytes = round_up(h.header_bytes, c->block_bytes);
    CHECK(vsr_io_layout(&options, &layout) == VSR_OK);
    CHECK(layout.metadata.size <= sizeof(metadata));
    CHECK(layout.payload.size <= sizeof(payload));
    region.base = metadata;
    region.size = layout.metadata.size;
    pool.base = payload;
    pool.size = layout.payload.size;
    CHECK(vsr_io_init(&options, &region, &pool, &h.io) == VSR_OK);
    h.replica = &h.io->replicas[REPLICA];
    h.replica->state = VSR_IO_REPLICA_RUNNING;
    h.replica->options.limits = limits;
    h.replica->options.durability = c->durability;
    h.replica->deadline_flush = DEADLINE_FLUSH;
    h.replica->deadline_sync = DEADLINE_SYNC;
    CHECK(vsr_io_codec_load_region(&limits, &bytes) == VSR_OK &&
          bytes <= LEASE_BYTES);
    memset(leases, 0, sizeof(leases));
    for (uint32_t i = 0; i < REGIONS; ++i) {
        leases[i].slab = NONE;
        vsr_io_bump_init(&leases[i].region,
                         lease_memory + (size_t)i * LEASE_BYTES, LEASE_BYTES);
    }
    h.replica->leases = leases;
    h.replica->regions_count = REGIONS;
    h.replica->leases_free = REGIONS;
    h.store = &h.replica->store;
    h.options = store_options(c);
    h.identity = c->identity;
    check_options(&h.options);
    CHECK(vsr_io_store_size(&h.options, &limits, &bytes, &alignment,
                            &h.tail_bytes, &tail_alignment) == VSR_OK);
    CHECK(bytes <= sizeof(store_metadata) &&
          h.tail_bytes <= sizeof(tail_memory));
    CHECK(alignment <= PAGE && tail_alignment == PAGE);
    CHECK(h.tail_bytes == c->cache_bytes + 2 * (uint64_t)c->block_bytes);
    memset(store_metadata, 0xEE, sizeof(store_metadata));
    memset(tail_memory, 0xEE, sizeof(tail_memory));
    vsr_io_store_init(h.store, store_metadata, bytes, tail_memory, h.tail_bytes,
                      &h.options, &limits, TAIL_REGION, DIRECTORY, AT_FDCWD);
    CHECK(h.store->state == VSR_IO_STORE_CLOSED);
    CHECK(h.store->header_bytes == h.header_bytes);
    CHECK(h.store->max_record_bytes == h.max_record);
}

static void harness_open(const struct config *c)
{
    harness_open_keep(c, false);
}

static void harness_close(void)
{
    CHECK(vsr_io_close(h.io) == VSR_OK);
    CHECK(vsr_io_deinit(h.io) == VSR_OK);
}

static uint64_t next_op(void)
{
    return h.next_op++;
}

/* The model's rule for slot reuse: a slot's never-rewrite bits are
 * forgotten once the store freed it (FREEING observed before the
 * superblock write that lets it be reused), never for a live slot. */
static void disk_track_freeing(void)
{
    for (uint32_t slot = 0; slot < h.store->slots; ++slot) {
        if (h.store->segments[slot].phase == VSR_IO_SEGMENT_FREEING ||
            h.store->segments[slot].phase == VSR_IO_SEGMENT_FLUSHING) {
            disk_forget_slot(slot_offset(slot), h.options.segment_bytes);
        }
    }
}

/* Collects the SQEs of one prepare into the pending table. */
static uint32_t harness_prepare(void)
{
    struct vsr_io_sqe sqes[PENDING_MAX];
    uint32_t count = 0;

    disk_track_freeing();
    vsr_io_store_prepare(h.io, REPLICA, sqes, PENDING_MAX, &count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = NONE;

        for (uint32_t j = 0; j < PENDING_MAX; ++j) {
            if (h.pending[j].state == 0) {
                at = j;
                break;
            }
        }
        CHECK(at != NONE);
        h.pending[at].sqe = sqes[i];
        if (sqes[i].opcode == VSR_IO_SQE_FSYNC) {
            memcpy(disk.covered, disk.dirty, sizeof(disk.covered));
        }
        h.pending[at].state = 1;
        h.pending_count++;
    }
    return count;
}

/* The store's poll, then the engine's part for the recovered anchor's image:
 * the application answers its INSTALL at once, with disk.image_status. */
static void harness_poll(void)
{
    const struct vsr_snapshot_task *task;
    struct vsr_op op;

    vsr_io_store_poll(h.io, REPLICA, h.now);
    if (!vsr_io_store_image_wanted(h.store)) {
        return;
    }
    CHECK(!vsr_io_store_base_wanted(h.store, NULL, NULL));
    vsr_io_store_image_install(h.store, &op);
    CHECK(!vsr_io_store_image_wanted(h.store));
    task = op.data;
    CHECK(op.type == VSR_OP_SNAPSHOT_INSTALL && op.arg == 0 &&
          vsr_io_store_image_owns(h.store, op.id));
    CHECK(task->checkpoint != NULL && task->op == task->checkpoint->op &&
          task->peer == 0 && task->basis == NULL);
    h.images++;
    CHECK(vsr_io_store_image_done(h.store, disk.image_status) == VSR_OK);
}

static bool in_tail(const void *addr, size_t length)
{
    const unsigned char *at = addr;

    return at >= tail_memory && length <= h.tail_bytes &&
           (size_t)(at - tail_memory) <= h.tail_bytes - length;
}

static bool in_pool(const void *addr, size_t length)
{
    const unsigned char *at = addr;

    return at >= payload && length <= sizeof(payload) &&
           (size_t)(at - payload) <= sizeof(payload) - length;
}

/* The writable view of a registered address a READ targets. */
static unsigned char *writable(const void *addr, size_t length)
{
    const unsigned char *at = addr;

    if (in_tail(addr, length)) {
        return tail_memory + (at - tail_memory);
    }
    CHECK(in_pool(addr, length));
    return payload + (at - payload);
}

/* The name in DIRECTORY that a path names. */
static const char *name_in_directory(const char *path)
{
    CHECK(strncmp(path, DIRECTORY "/", sizeof(DIRECTORY)) == 0);
    return path + sizeof(DIRECTORY);
}

/* A rename of `log` or a clients file: only to its name with the one suffix
 * of this start, the log last and closed, nothing written to a file yet. */
static void disk_set_aside(const char *from, const char *to)
{
    bool log = strcmp(from, "log") == 0;
    size_t stem = strlen(from);
    struct disk_file file;

    CHECK(log || (clients_stem(from) && stem == 40));
    CHECK(strncmp(to, from, stem) == 0 && suffixed(to, stem));
    CHECK(disk_find(to) == NULL); /* Nothing set aside is replaced. */
    CHECK(disk.writes == 0 && disk.fallocates == 0);
    CHECK(disk.suffix[0] == '\0' || strcmp(disk.suffix, to + stem) == 0);
    memcpy(disk.suffix, to + stem, strlen(to + stem) + 1);
    disk.renames++;
    if (log) {
        uint32_t image = 0;

        CHECK(disk.exists && disk.slot == -1);
        CHECK(disk_count(file_clients) == 0);
        for (uint32_t i = 0; i < disk.files_count; ++i) {
            if (disk.files[i].is_log != 0 && disk.files[i].content == image) {
                image++;
                i = UINT32_MAX; /* From the first one again. */
            }
        }
        CHECK(image < ASIDE_IMAGES);
        memcpy(aside_images[image], disk_image, DISK_BYTES);
        disk_add(to, DT_REG, image);
        disk_find(to)->is_log = 1;
        disk_find(to)->size = disk.size;
        memset(disk_find(to)->media, 0, DISK_NAME);
        memcpy(disk_find(to)->media, disk.exists_media ? "log" : to,
               disk.exists_media ? 4 : strlen(to));
        disk.exists = false;
        return;
    }
    CHECK(disk_find(from) != NULL && file_clients(disk_find(from)));
    /* The entry moves to the end and the last one into its place: a pass
     * over the directory that goes on misses that one. */
    file = *disk_find(from);
    *disk_find(from) = disk.files[disk.files_count - 1];
    memset(file.name, 0, DISK_NAME);
    memcpy(file.name, to, strlen(to));
    disk.files[disk.files_count - 1] = file;
}

/* The unlink of a stray, under RECOVER alone: a clients file or a fetch's
 * temporary one, once the log is whole on media with its new run, its name the
 * log's still. The entries move as at a rename. */
static void disk_unlink_stray(const char *name)
{
    struct disk_file *entry = disk_find(name);
    struct disk_file file;

    CHECK(h.store->start_mode == VSR_START_RECOVER);
    CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
    CHECK(clients_stem(name) &&
          (name[40] == '\0' || strcmp(name + 40, ".tmp") == 0));
    CHECK(entry != NULL && entry->type != DT_DIR);
    CHECK(disk.exists && disk.writes == 1 && disk.renames == 0);
    CHECK(disk.flushes ==
          (h.options.sync_mode == VSR_IO_SYNC_FDATASYNC ? 2u : 0u));
    CHECK(memchr(disk.dirty, 1, sizeof(disk.dirty)) == NULL);
    disk.unlinks++;
    file = *entry;
    *entry = disk.files[disk.files_count - 1];
    memset(file.name, 0, DISK_NAME);
    disk.files[disk.files_count - 1] = file;
}

/* One read of the directory: `.`, `..`, the log's two names, the files. */
static int32_t disk_list(unsigned char *out, uint64_t length, uint64_t from)
{
    uint64_t bytes = 0;
    uint32_t entries = 0;

    for (uint64_t at = from; at < 4 + (uint64_t)disk.files_count; ++at) {
        static const char *const names[4] = {".", "..", "log", "log.tmp"};
        const struct disk_file *file = at >= 4 ? &disk.files[at - 4] : NULL;
        const char *name = file != NULL ? file->name : names[at];
        size_t size = offsetof(struct vsr_io_dirent, name) + strlen(name) + 1;
        struct vsr_io_dirent *entry =
            (struct vsr_io_dirent *)(void *)(out + bytes);

        if ((at == 2 && !disk.exists) || (at == 3 && !disk.tmp) ||
            name[0] == '\0') {
            continue;
        }
        size = (size + 7) / 8 * 8;
        if (bytes + size > length ||
            (disk.list_entries != 0 && entries == disk.list_entries)) {
            break;
        }
        memset(entry, 0, size);
        entry->inode = 100 + at;
        entry->position = (int64_t)at + 1;
        entry->length = (uint16_t)size;
        entry->type = file != NULL ? file->type : at < 2 ? DT_DIR : DT_REG;
        memcpy(entry->name, name, strlen(name));
        bytes += size;
        entries++;
    }
    return (int32_t)bytes;
}

/* Applies one SQE to the disk and returns its result, or false when the
 * operation is lost (a torn write). */
static bool disk_apply(const struct vsr_io_sqe *sqe, int32_t *result)
{
    uint64_t end;

    switch (sqe->opcode) {
    case VSR_IO_SQE_OPENAT: {
        bool create = (sqe->op_flags & O_CREAT) != 0;

        CHECK(sqe->fd == AT_FDCWD);
        CHECK(sqe->flags == VSR_IO_SQE_DIRECT);
        CHECK(sqe->fd2 >= (int32_t)FILE_SLOT_BASE);
        if ((sqe->op_flags & O_DIRECTORY) != 0) {
            CHECK(strcmp(sqe->addr, DIRECTORY) == 0);
            CHECK(sqe->op_flags == (O_RDONLY | O_DIRECTORY));
            CHECK(disk.dir_slot == -1); /* Opened once. */
            disk.dir_slot = sqe->fd2;
            *result = sqe->fd2;
            return true;
        }
        CHECK(sqe->fd2 != disk.dir_slot);
        CHECK(strcmp(sqe->addr,
                     create ? DIRECTORY "/log.tmp" : DIRECTORY "/log") == 0);
        CHECK((sqe->op_flags & O_ACCMODE) == O_RDWR);
        CHECK(((sqe->op_flags & O_DIRECT) != 0) == (h.options.direct_io != 0));
        CHECK(((sqe->op_flags & O_DSYNC) != 0) ==
              (h.options.sync_mode == VSR_IO_SYNC_DSYNC));
        if (create) {
            CHECK((sqe->op_flags & O_TRUNC) != 0);
            CHECK((sqe->op_flags & O_EXCL) == 0);
            CHECK(sqe->length == 0644);
            CHECK(!disk.exists); /* Only a missing log is created... */
            CHECK(disk.renames_flushed == disk.renames); /* ...for good. */
            disk.tmp = true;
            disk.size = 0;
            memset(disk_image, 0, sizeof(disk_image));
            memset(disk.once, 0, sizeof(disk.once));
            memset(disk.dirty, 0, sizeof(disk.dirty));
        } else if (!disk.exists) {
            *result = -ENOENT;
            return true;
        }
        disk.slot = sqe->fd2;
        disk.flags = sqe->op_flags;
        *result = sqe->fd2;
        return true;
    }
    case VSR_IO_SQE_RENAMEAT:
        CHECK(sqe->fd == AT_FDCWD && sqe->flags == 0 && sqe->op_flags == 0);
        if (strcmp(sqe->addr, DIRECTORY "/log.tmp") != 0) {
            disk_set_aside(name_in_directory(sqe->addr),
                           name_in_directory(sqe->addr2));
            *result = 0;
            return true;
        }
        CHECK(strcmp(sqe->addr2, DIRECTORY "/log") == 0);
        CHECK(disk.tmp && !disk.exists);
        disk.tmp = false;
        disk.exists = true;
        *result = 0;
        return true;
    case VSR_IO_SQE_UNLINKAT:
        CHECK(sqe->fd == AT_FDCWD && sqe->flags == 0 && sqe->op_flags == 0);
        disk_unlink_stray(name_in_directory(sqe->addr));
        *result = 0;
        return true;
    case VSR_IO_SQE_GETDENTS:
        CHECK(sqe->fd == AT_FDCWD && sqe->flags == 0 && sqe->op_flags == 0);
        CHECK(strcmp(sqe->addr, DIRECTORY) == 0);
        CHECK(in_tail(sqe->addr2, sqe->length) && sqe->length >= 4096);
        CHECK((uintptr_t)sqe->addr2 % 8 == 0);
        disk.listings++;
        *result = disk_list(writable(sqe->addr2, sqe->length), sqe->length,
                            sqe->offset);
        return true;
    case VSR_IO_SQE_CLOSE:
        CHECK(sqe->flags == VSR_IO_SQE_FIXED_FILE && sqe->fd == disk.slot);
        disk.slot = -1;
        *result = 0;
        return true;
    case VSR_IO_SQE_FALLOCATE:
        CHECK(sqe->flags == VSR_IO_SQE_FIXED_FILE && sqe->fd == disk.slot);
        CHECK(sqe->op_flags == 0);
        end = sqe->offset + sqe->length;
        CHECK(end <= DISK_BYTES);
        CHECK(sqe->offset == disk.size); /* Sequential preallocation. */
        if (disk.full_at != 0 && disk_count(file_aside) >= disk.full_at) {
            disk.full_rounds++;
            *result = -ENOSPC;
            return true;
        }
        if (end > disk.size) {
            disk.size = end;
        }
        disk.fallocates++;
        *result = 0;
        return true;
    case VSR_IO_SQE_WRITE: {
        uint64_t first;
        uint64_t blocks;
        uint64_t keep;

        CHECK(sqe->flags == (VSR_IO_SQE_FIXED_FILE | VSR_IO_SQE_FIXED_BUFFER));
        CHECK(sqe->fd == disk.slot);
        CHECK(sqe->buffer_index == TAIL_REGION);
        CHECK(in_tail(sqe->addr, sqe->length));
        CHECK(sqe->length > 0);
        /* What the write-behind hold leaves unissued at most, also when it is
         * written again (decisions/no-split-writes). */
        CHECK(sqe->length <=
              h.options.write_behind_bytes + h.max_record + BLOCK);
        if (sqe->offset >= slot_offset(0)) {
            /* A segment's bytes come from the ring, contiguous in it (the
             * superblocks follow the ring in the tail region). */
            const unsigned char *at = sqe->addr;

            CHECK(at >= h.store->ring &&
                  (uint64_t)(at - h.store->ring) + sqe->length <=
                      h.store->ring_size);
        }
        if ((disk.flags & O_DIRECT) != 0) {
            CHECK(sqe->offset % BLOCK == 0 && sqe->length % BLOCK == 0);
        }
        end = sqe->offset + sqe->length;
        CHECK(end <= disk.size);
        if (disk.fail_write != 0) {
            *result = disk.fail_write;
            disk.fail_write = 0;
            return true;
        }
        first = sqe->offset / BLOCK;
        blocks = (sqe->length + BLOCK - 1) / BLOCK;
        keep = disk.tear_armed != 0 ? disk.tear_blocks : blocks;
        if (disk_trace) {
            fprintf(stderr, "disk: write %" PRIu64 "+%u%s\n", sqe->offset,
                    sqe->length, disk.tear_armed != 0 ? " (torn)" : "");
        }
        for (uint64_t b = 0; b < blocks && b < keep; ++b) {
            uint64_t at = first + b;
            uint64_t from = at * BLOCK;
            uint64_t to = from + BLOCK < end ? from + BLOCK : end;

            if (from >= slot_offset(0)) {
                /* Never rewritten, but with the same bytes after a failure. */
                CHECK(disk.once[at] == 0 ||
                      (disk.again[at] != 0 &&
                       memcmp(disk_written + from,
                              (const unsigned char *)sqe->addr +
                                  (from - sqe->offset),
                              to - from) == 0));
                disk.once[at] = 1;
                disk.again[at] =
                    disk.flush_failed || disk.fail_times != 0 ? 1 : 0;
                memcpy(disk_written + from,
                       (const unsigned char *)sqe->addr + (from - sqe->offset),
                       to - from);
            }
            disk.lost[at] = 0;
            if (at < 2) {
                /* The newest superblock stands for the older one, whose copy
                 * a failed flush may have lost too. */
                disk_supersede((const unsigned char *)sqe->addr, at);
            }
            disk.covered[at] = 0;
            memcpy(disk_image + from,
                   (const unsigned char *)sqe->addr + (from - sqe->offset),
                   to - from);
            disk.dirty[at] = (disk.flags & O_DSYNC) == 0 ? 1 : 0;
            if ((disk.flags & O_DSYNC) != 0) {
                memcpy(disk_flushed + from, disk_image + from, to - from);
            }
        }
        disk.writes++;
        if (disk.tear_armed != 0) {
            disk.tear_armed = 0;
            return false;
        }
        *result = (int32_t)sqe->length;
        return true;
    }
    case VSR_IO_SQE_FSYNC:
        CHECK(sqe->flags == VSR_IO_SQE_FIXED_FILE);
        if (sqe->fd == disk.dir_slot) {
            CHECK(sqe->op_flags == 0);
            disk.dir_flushes++;
            disk.exists_media = disk.exists;
            disk.tmp_media = disk.tmp;
            disk_forget_unlinked();
            for (uint32_t i = 0; i < disk.files_count; ++i) {
                memcpy(disk.files[i].media, disk.files[i].name, DISK_NAME);
            }
            disk.renames_flushed = disk.renames;
            *result = 0;
            return true;
        }
        CHECK(sqe->fd == disk.slot);
        /* Of a log in use only the data; of a new one the size too. */
        CHECK(sqe->op_flags == (disk.exists ? VSR_IO_FSYNC_DATASYNC : 0));
        disk.flushes++;
        if (disk_trace) {
            fprintf(stderr, "disk: flush\n");
        }
        if (disk.fail_flush != 0) {
            *result = disk.fail_flush;
            disk.fail_flush = 0;
            return true;
        }
        CHECK(memchr(disk.lost, 1, sizeof(disk.lost)) == NULL);
        disk.flush_failed = false;
        for (uint64_t at = 0; at < DISK_BLOCKS; ++at) {
            if (disk.dirty[at] != 0 && disk.covered[at] == 0) {
                continue;
            }
            if (disk.dirty[at] != 0) {
                disk.again[at] = 0;
                disk.dirty[at] = 0;
            }
            memcpy(disk_flushed + at * BLOCK, disk_image + at * BLOCK, BLOCK);
        }
        disk.size_media = disk.size;
        *result = 0;
        return true;
    case VSR_IO_SQE_STATX: {
        struct statx *out;

        CHECK(sqe->fd == AT_FDCWD && sqe->flags == 0);
        CHECK(strcmp(sqe->addr, DIRECTORY "/log") == 0);
        CHECK((sqe->length & STATX_SIZE) != 0 && sqe->addr2 != NULL);
        out = (struct statx *)(void *)writable(sqe->addr2, sizeof(*out));
        if (!disk.exists) {
            *result = -ENOENT;
            return true;
        }
        memset(out, 0, sizeof(*out));
        out->stx_mask = STATX_SIZE;
        out->stx_size = disk.size;
        disk.stats++;
        *result = 0;
        return true;
    }
    case VSR_IO_SQE_READ: {
        const unsigned char *image = disk_image;
        uint64_t size = disk.size;

        CHECK((sqe->flags & VSR_IO_SQE_FIXED_FILE) != 0);
        if ((sqe->flags & VSR_IO_SQE_FIXED_BUFFER) != 0 &&
            in_pool(sqe->addr, sqe->length)) {
            CHECK(sqe->buffer_index == h.io->pool.region_index);
        }
        if (sqe->fd == disk.base_slot) {
            image = base_image;
            size = disk.base_size;
        } else {
            CHECK(sqe->fd == disk.slot);
            if ((disk.flags & O_DIRECT) != 0) {
                CHECK(sqe->offset % BLOCK == 0 && sqe->length % BLOCK == 0);
            }
        }
        CHECK(sqe->offset <= size);
        disk.reads++;
        if (disk.fail_read != 0) {
            *result = disk.fail_read;
            disk.fail_read = 0;
            return true;
        }
        end = sqe->offset + sqe->length;
        if (end > size) {
            end = size;
        }
        if (disk.short_read != 0) {
            end = sqe->offset + disk.short_read;
            disk.short_read = 0;
        }
        memcpy(writable(sqe->addr, sqe->length), image + sqe->offset,
               end - sqe->offset);
        if (disk.flip_armed != 0 && image == disk_image &&
            disk.flip_offset >= sqe->offset && disk.flip_offset < end) {
            writable(sqe->addr, sqe->length)[disk.flip_offset - sqe->offset] ^=
                0xFF;
            disk.flip_armed = 0;
        }
        *result = (int32_t)(end - sqe->offset);
        return true;
    }
    default:
        CHECK(false);
        return false;
    }
}

/* Completes pending SQE `at` with `result`, the disk untouched but for what
 * a failed flush drops. */
static void harness_complete_with(uint32_t at, int32_t result)
{
    struct pending *p = &h.pending[at];
    struct vsr_io_cqe cqe;
    struct vsr_io_slot *slot;
    uint32_t index = NONE;

    CHECK(p->state == 1);
    p->state = 0;
    h.pending_count--;
    memset(&cqe, 0, sizeof(cqe));
    cqe.user_data = p->sqe.user_data;
    cqe.result = result;
    slot = vsr_io_slots_resolve(&h.io->slots, cqe.user_data, &index);
    CHECK(slot != NULL && slot->owner == REPLICA);
    if (p->sqe.opcode == VSR_IO_SQE_WRITE && result != (int32_t)p->sqe.length &&
        h.store->state == VSR_IO_STORE_READY) {
        disk_fail_write(&p->sqe);
    }
    if (p->sqe.opcode == VSR_IO_SQE_FSYNC && result < 0 &&
        h.store->state == VSR_IO_STORE_READY) {
        disk_fail_flush();
    }
    vsr_io_store_complete(h.io, REPLICA, index, &cqe);
}

static struct record record_of(const struct vsr_io_sqe *sqe)
{
    struct record record = {sqe->opcode, 0};

    switch (sqe->opcode) {
    case VSR_IO_SQE_OPENAT:
        record.detail = (sqe->op_flags & O_DIRECTORY) != 0 ? 0
                        : (sqe->op_flags & O_CREAT) == 0   ? 1
                                                           : 2;
        break;
    case VSR_IO_SQE_FSYNC:
        /* The directory, a new log, a log before and after the WRITE of its
         * superblock. */
        record.detail = sqe->fd == disk.dir_slot ? 0
                        : sqe->op_flags == 0     ? 1
                                                 : 2 + disk.writes;
        break;
    case VSR_IO_SQE_READ:
    case VSR_IO_SQE_WRITE:
    case VSR_IO_SQE_FALLOCATE:
    case VSR_IO_SQE_GETDENTS:
        record.detail = sqe->offset;
        break;
    case VSR_IO_SQE_RENAMEAT:
        /* Of log.tmp, the log, a clients file. */
        record.detail = strcmp(sqe->addr, DIRECTORY "/log.tmp") == 0 ? 0
                        : strcmp(sqe->addr, DIRECTORY "/log") == 0   ? 1
                                                                     : 2;
        break;
    default:
        break;
    }
    return record;
}

static bool record_equal(struct record a, struct record b)
{
    return a.opcode == b.opcode && a.detail == b.detail;
}

/* Completes pending SQE `at`: applies it and feeds the CQE back. */
static void harness_complete(uint32_t at)
{
    int32_t result = 0;

    CHECK(h.pending[at].state == 1);
    for (uint32_t i = 0; i < DISK_FAULTS; ++i) {
        struct record_fault *fault = &disk.faults[i];

        if (fault->times > 0 &&
            record_equal(fault->record, record_of(&h.pending[at].sqe))) {
            fault->times--;
            harness_complete_with(at, fault->result);
            return;
        }
    }
    disk_track_freeing();
    if (disk.fail_times > 0 && h.pending[at].sqe.opcode == disk.fail_opcode &&
        disk.tear_armed == 0) {
        result = disk.fail_result != 0 ? disk.fail_result
                                       : (int32_t)h.pending[at].sqe.length - 8;
        if (disk.fail_opcode == VSR_IO_SQE_WRITE) {
            disk.tear_armed = 1;
            disk.tear_blocks = disk_fail_bits() % 4;
            CHECK(!disk_apply(&h.pending[at].sqe, &result));
        }
        disk.fail_times--;
        harness_complete_with(at, result);
        return;
    }
    if (!disk_apply(&h.pending[at].sqe, &result)) {
        h.pending[at].state = 0;
        h.pending_count--;
        h.lost = true;
        return; /* Lost: the completion never arrives. */
    }
    harness_complete_with(at, result);
}

/* The oldest pending SQE, or NONE. */
static uint32_t pending_first(void)
{
    for (uint32_t i = 0; i < PENDING_MAX; ++i) {
        if (h.pending[i].state == 1) {
            return i;
        }
    }
    return NONE;
}

static uint32_t pending_of(uint8_t opcode)
{
    for (uint32_t i = 0; i < PENDING_MAX; ++i) {
        if (h.pending[i].state == 1 && h.pending[i].sqe.opcode == opcode) {
            return i;
        }
    }
    return NONE;
}

/* The newest pending SQE of the opcode. */
static uint32_t pending_last_of(uint8_t opcode)
{
    uint32_t found = NONE;

    for (uint32_t i = 0; i < PENDING_MAX; ++i) {
        if (h.pending[i].state == 1 && h.pending[i].sqe.opcode == opcode) {
            found = i;
        }
    }
    return found;
}

/* Runs prepare and completes everything, in order, until quiescent; the
 * clock moves to the end of each wait for a failed operation. */
static void harness_run(void)
{
    for (unsigned rounds = 0; rounds < 1000; ++rounds) {
        uint32_t at;

        harness_poll();
        harness_prepare();
        at = pending_first();
        if (at == NONE && h.store->waiting != 0 && !h.lost) {
            harness_poll();
            h.now = vsr_io_store_deadline(h.store);
            CHECK(h.now != VSR_NO_DEADLINE);
            continue;
        }
        if (at == NONE) {
            return;
        }
        while (at != NONE) {
            harness_complete(at);
            at = pending_first();
        }
    }
    CHECK(false); /* Never quiescent. */
}

static bool next_completion(struct vsr_io_completion *out)
{
    return vsr_io_store_next_completion(h.store, out);
}

static void expect_completion(uint64_t op, int32_t status)
{
    struct vsr_io_completion completion;

    CHECK(next_completion(&completion));
    if (completion.op != op) {
        fprintf(stderr,
                "completion op %" PRIu64 " status %d, expected %" PRIu64 "\n",
                completion.op, completion.status, op);
    }
    CHECK(completion.op == op);
    if (completion.status != status) {
        fprintf(stderr, "completion op %" PRIu64 " status %d, expected %d\n",
                completion.op, completion.status, status);
    }
    CHECK(completion.status == status);
    CHECK(completion.lease == NONE);
    CHECK(completion.data == NULL);
}

static void expect_no_completion(void)
{
    struct vsr_io_completion completion;
    bool found = next_completion(&completion);

    if (found) {
        fprintf(stderr, "completion op %" PRIu64 " status %d, expected none\n",
                completion.op, completion.status);
    }
    CHECK(!found);
}

/* Prepares the next record of an open, which issues one at a time, and
 * returns its index; NONE once the open is over. */
static uint32_t open_next(void)
{
    uint32_t at;

    CHECK(h.pending_count == 0);
    harness_poll();
    if (h.store->state == VSR_IO_STORE_READY) {
        return NONE; /* A held STORE's write may follow. */
    }
    if (harness_prepare() == 0) {
        CHECK(h.store->state == VSR_IO_STORE_READY ||
              h.store->state == VSR_IO_STORE_FAILED);
        return NONE;
    }
    CHECK(h.pending_count == 1 && h.store->state != VSR_IO_STORE_READY);
    at = pending_first();
    CHECK(harness_prepare() == 0);
    return at;
}

/* The same, of the opcode given. */
static uint32_t open_expect(uint8_t opcode)
{
    uint32_t at = open_next();

    CHECK(at != NONE && h.pending[at].sqe.opcode == opcode);
    return at;
}

/* Opens the store with `mode` and drives creation to READY. */
static uint64_t harness_start(uint32_t mode)
{
    struct vsr_store_read read;
    uint64_t op = next_op();

    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    vsr_io_store_open(h.store, mode, &h.identity, op, &read);
    CHECK(h.store->state == VSR_IO_STORE_OPENING);
    harness_run();
    CHECK(h.store->state == VSR_IO_STORE_READY);
    expect_completion(op, VSR_IO_NOT_FOUND);
    expect_no_completion();
    disk.flushes = 0; /* The tests count the flushes after the creation's. */
    return op;
}

/* -------------------------------------------------------------------------
 * Transactions
 * ---------------------------------------------------------------------- */

struct txn {
    struct vsr_store store;
    struct vsr_change changes[3];
    struct vsr_entry entries[4];
    struct vsr_blob blobs[4];
    struct vsr_span spans[4];
    unsigned char bodies[4][BODY_MAX];
    struct vsr_client_record records[4];
    struct vsr_span result_spans[4];
    unsigned char results[4][64];
    struct vsr_hard_state hard;
    struct vsr_epoch epoch;
    struct vsr_membership membership;
    struct vsr_member members[3];
    struct vsr_checkpoint checkpoint;
    struct vsr_span manifest;
    unsigned char manifest_bytes[16];
    struct vsr_store_identity identity;
    size_t bytes;         /* Encoded record bytes. */
    uint64_t file_offset; /* Where it was packed, when submit saw it. */
};

static struct txn txns[TXN_MAX];

static void feeds_reset(void);

/* Mixed into the bytes of every transaction built after it is set: the
 * random walk sets one value per run, so that a run's transaction at a
 * sequence differs from the one an older run packed there and no torn
 * rewrite splices the two into one CRC-valid record the model cannot
 * know (decisions/log-format covers a splice with the next record). 0
 * otherwise. */
static uint32_t txn_salt;

static void txns_reset(void)
{
    memset(txns, 0, sizeof(txns));
    txn_salt = 0;
    feeds_reset();
}

/* The log end after the transactions below `sequence`: APPENDs extend
 * it, a TRUNCATE cuts it; the first op is 1 (the core's genesis). */
static uint64_t log_end_before(uint64_t sequence)
{
    uint64_t end = 1;

    for (uint64_t q = 1; q < sequence; ++q) {
        const struct txn *t = &txns[q];

        for (uint32_t i = 0; i < t->store.count; ++i) {
            const struct vsr_change *change = &t->store.changes[i];

            /* An APPEND of held entries leaves the end. */
            if (change->type == VSR_STORE_APPEND &&
                change->first + change->count > end) {
                end = change->first + change->count;
            } else if (change->type == VSR_STORE_TRUNCATE) {
                end = change->first;
            }
        }
    }
    return end;
}

/* The hard state after the transactions below `sequence`: what one that
 * names no other keeps of it. Zero before the first. */
static struct vsr_hard_state hard_before(uint64_t sequence)
{
    const struct vsr_hard_state none = {0};

    for (uint64_t q = sequence; q-- > 1;) {
        for (uint32_t i = 0; i < txns[q].store.count; ++i) {
            if (txns[q].store.changes[i].type == VSR_STORE_HARD_STATE) {
                return *(const struct vsr_hard_state *)txns[q]
                            .store.changes[i]
                            .data;
            }
        }
    }
    return none;
}

/* Transactions are built in the static table by sequence and pinned
 * there until the test ends: begin, add changes, finish. */
static struct txn *txn_begin(uint64_t sequence)
{
    struct txn *t;

    CHECK(sequence >= 1 && sequence < TXN_MAX);
    t = &txns[sequence];
    memset(t, 0, sizeof(*t));
    t->store.sequence = sequence;
    t->store.changes = t->changes;
    return t;
}

static void txn_add(struct txn *t, uint32_t type, uint64_t first,
                    uint32_t count, const void *data)
{
    struct vsr_change *change;

    CHECK(t->store.count < 3);
    change = &t->changes[t->store.count++];
    change->type = type;
    change->count = count;
    change->first = first;
    change->data = data;
}

static const struct txn *txn_finish(struct txn *t)
{
    CHECK(vsr_io_codec_record_bytes(&t->store, &limits, &t->bytes) == VSR_OK);
    return t;
}

/* `count` COMMAND entries of `body` bytes each from op `first`, for
 * `client` (zero: alternating default clients) with request numbers
 * from `number`. */
static void txn_entries(struct txn *t, uint64_t first, uint32_t count,
                        size_t body, struct vsr_id client, uint64_t number)
{
    uint64_t sequence = t->store.sequence;

    CHECK(count >= 1 && count <= 4 && body <= BODY_MAX);
    for (uint32_t i = 0; i < count; ++i) {
        struct vsr_entry *entry = &t->entries[i];

        for (size_t b = 0; b < body; ++b) {
            t->bodies[i][b] =
                (unsigned char)(sequence * 31u + (uint64_t)i * 7u + b +
                                (uint64_t)txn_salt * 101u);
        }
        t->spans[i].data = t->bodies[i];
        t->spans[i].size = body;
        t->blobs[i].spans = body > 0 ? &t->spans[i] : NULL;
        t->blobs[i].size = body;
        t->blobs[i].count = body > 0 ? 1 : 0;
        entry->op = first + i;
        entry->epoch = 0;
        entry->view = 1 + txn_salt;
        if (client.hi == 0 && client.lo == 0) {
            entry->request.client.hi = 0x1000 + (i % 2);
            entry->request.client.lo = 1;
            entry->request.number = sequence;
        } else {
            entry->request.client = client;
            entry->request.number = number + i;
        }
        entry->type = VSR_REQUEST_COMMAND;
        entry->body = &t->blobs[i];
    }
    txn_add(t, VSR_STORE_APPEND, first, count, t->entries);
}

/* An APPEND at the log end of `sequence`. */
static const struct txn *txn_append(uint64_t sequence, uint32_t count,
                                    size_t body)
{
    struct txn *t = txn_begin(sequence);
    struct vsr_id none = {0, 0};

    txn_entries(t, log_end_before(sequence), count, body, none, 0);
    return txn_finish(t);
}

/* An APPEND of entries of one client, numbered from `number`. */
static const struct txn *txn_append_client(uint64_t sequence, uint32_t count,
                                           size_t body, struct vsr_id client,
                                           uint64_t number)
{
    struct txn *t = txn_begin(sequence);

    txn_entries(t, log_end_before(sequence), count, body, client, number);
    return txn_finish(t);
}

/* A TRUNCATE at `first`, followed by an APPEND of `count` entries there
 * when count is nonzero. */
static const struct txn *txn_truncate(uint64_t sequence, uint64_t first,
                                      uint32_t count, size_t body)
{
    struct txn *t = txn_begin(sequence);
    struct vsr_id none = {0, 0};

    txn_add(t, VSR_STORE_TRUNCATE, first, 0, NULL);
    if (count > 0) {
        txn_entries(t, first, count, body, none, 0);
    }
    return txn_finish(t);
}

/* A TRIM to `first`: the smallest record (header and one descriptor). */
static const struct txn *txn_trim(uint64_t sequence, uint64_t first)
{
    struct txn *t = txn_begin(sequence);

    txn_add(t, VSR_STORE_TRIM, first, 0, NULL);
    return txn_finish(t);
}

/* CLIENTS records: for each i, client ids[i] completed request
 * numbers[i] at ops[i] with a result of `result` bytes. */
static const struct txn *txn_clients(uint64_t sequence, uint32_t count,
                                     const struct vsr_id *ids,
                                     const uint64_t *numbers,
                                     const uint64_t *ops, size_t result)
{
    struct txn *t = txn_begin(sequence);

    CHECK(count >= 1 && count <= 4 && result <= 64);
    for (uint32_t i = 0; i < count; ++i) {
        struct vsr_client_record *record = &t->records[i];

        for (size_t b = 0; b < result; ++b) {
            t->results[i][b] = (unsigned char)(numbers[i] * 13u + b +
                                               (uint64_t)txn_salt * 101u);
        }
        t->result_spans[i].data = t->results[i];
        t->result_spans[i].size = result;
        record->request.client = ids[i];
        record->request.number = numbers[i];
        record->op = ops[i];
        record->result.code = 0;
        record->result.data.spans = result > 0 ? &t->result_spans[i] : NULL;
        record->result.data.size = result;
        record->result.data.count = result > 0 ? 1 : 0;
    }
    txn_add(t, VSR_STORE_CLIENTS, 0, count, t->records);
    return txn_finish(t);
}

/* One steady epoch of one FULL member. */
static void txn_epoch(struct txn *t)
{
    t->members[0].id = 1;
    t->members[0].role = VSR_MEMBER_FULL;
    t->membership.epoch = 0;
    t->membership.members = t->members;
    t->membership.count = 1;
    t->membership.faults = 0;
    t->epoch.current = &t->membership;
    t->epoch.previous = NULL;
    t->epoch.boundary = 0;
    t->epoch.phase = VSR_EPOCH_STEADY;
}

static void txn_hard_state(struct txn *t, uint32_t role)
{
    txn_epoch(t);
    t->hard.view = 1;
    t->hard.last_normal_view = 1;
    t->hard.committed = hard_before(t->store.sequence).committed;
    t->hard.epoch = &t->epoch;
    t->hard.state = VSR_HARD_NORMAL;
    t->hard.role = role;
    txn_add(t, VSR_STORE_HARD_STATE, 0, 1, &t->hard);
}

/* Transaction 1 of a new store: IDENTITY then HARD_STATE with `role`. */
static const struct txn *txn_identity(uint64_t sequence, uint32_t role)
{
    struct txn *t = txn_begin(sequence);

    t->identity.cluster.hi = 0x77;
    t->identity.cluster.lo = 0x99;
    t->identity.replica = 3;
    t->identity.durability = h.identity.durability;
    txn_add(t, VSR_STORE_IDENTITY, 0, 1, &t->identity);
    txn_hard_state(t, role);
    return txn_finish(t);
}

static const struct txn *txn_hard(uint64_t sequence, uint32_t role)
{
    struct txn *t = txn_begin(sequence);

    txn_hard_state(t, role);
    return txn_finish(t);
}

static void txn_checkpoint(struct txn *t, struct vsr_id id, uint64_t op)
{
    txn_epoch(t);
    for (size_t b = 0; b < sizeof(t->manifest_bytes); ++b) {
        t->manifest_bytes[b] = (unsigned char)(id.lo + b);
    }
    t->manifest.data = t->manifest_bytes;
    t->manifest.size = sizeof(t->manifest_bytes);
    t->checkpoint.id = id;
    t->checkpoint.op = op;
    t->checkpoint.view = 1;
    t->checkpoint.epoch = &t->epoch;
    t->checkpoint.manifest.spans = &t->manifest;
    t->checkpoint.manifest.size = sizeof(t->manifest_bytes);
    t->checkpoint.manifest.count = 1;
}

/* Restart metadata after the first two ops survived. The higher promise is
 * for a ballot the replica has not installed. */
static struct txn *txn_restart_hard(uint64_t sequence)
{
    struct txn *t = txn_begin(sequence);

    txn_hard_state(t, VSR_MEMBER_FULL);
    t->hard.view = VSR_VIEW_FIRST(2);
    t->hard.last_normal_view = VSR_VIEW_FIRST(2);
    t->hard.committed = 2;
    t->hard.promised = VSR_VIEW_FIRST(3) + 5;
    t->hard.survived = 2;
    t->hard.recovery_owed = VSR_OWED_STORE;
    t->hard.origin = 1;
    t->hard.partial = 1;
    return t;
}

/* The hard state beside a checkpoint of `op`, which is committed (the core
 * starts from no row that says otherwise): the log's own so far, under
 * `role`. */
static void txn_committed(struct txn *t, uint64_t op, uint32_t role)
{
    const struct vsr_hard_state before = hard_before(t->store.sequence);

    txn_hard_state(t, role);
    if (before.epoch != NULL) {
        t->hard = before;
        t->hard.role = role;
    }
    if (op > t->hard.committed) {
        t->hard.committed = op;
    }
}

/* A PUBLISH under the role the log has so far. */
static const struct txn *txn_publish(uint64_t sequence, struct vsr_id id,
                                     uint64_t op)
{
    uint32_t role = hard_before(sequence).role;
    struct txn *t = txn_begin(sequence);

    txn_checkpoint(t, id, op);
    txn_add(t, VSR_STORE_PUBLISH_CHECKPOINT, 0, 1, &t->checkpoint);
    txn_committed(t, op, role);
    return txn_finish(t);
}

/* A RESTORE with the HARD_STATE the contract requires beside it. */
static const struct txn *txn_restore(uint64_t sequence, struct vsr_id id,
                                     uint64_t op, uint32_t role)
{
    struct txn *t = txn_begin(sequence);

    txn_checkpoint(t, id, op);
    txn_add(t, VSR_STORE_RESTORE_CHECKPOINT, 0, 1, &t->checkpoint);
    txn_committed(t, op, role);
    return txn_finish(t);
}

/* Submits a STORE and returns its op id. */
static uint64_t submit(const struct txn *t)
{
    uint64_t op = next_op();

    CHECK(vsr_io_store_store(h.store, op, &t->store) == VSR_OK);
    if (h.store->readable == t->store.sequence) {
        /* Packed at once: its file offset for the tests that damage it. */
        txns[t->store.sequence].file_offset = h.store->file_head - t->bytes;
    }
    return op;
}

static uint64_t submit_sync(uint64_t sequence)
{
    uint64_t op = next_op();

    CHECK(vsr_io_store_sync(h.store, op, sequence) == VSR_OK);
    return op;
}

static uint64_t submit_reclaim(uint64_t oldest)
{
    uint64_t op = next_op();

    CHECK(vsr_io_store_reclaim(h.store, op, oldest) == VSR_OK);
    return op;
}

/* -------------------------------------------------------------------------
 * Loads
 * ---------------------------------------------------------------------- */

static struct vsr_store_read read_of(uint32_t type, uint64_t sequence,
                                     struct vsr_id client)
{
    struct vsr_store_read read;

    memset(&read, 0, sizeof(read));
    read.type = type;
    read.sequence = sequence;
    read.client = client;
    read.max_count = 1;
    read.max_bytes = limits.message_bytes;
    return read;
}

static uint64_t load_log(uint64_t sequence, uint64_t first, uint64_t end,
                         uint32_t max_count, uint64_t max_bytes)
{
    struct vsr_id none = {0, 0};
    struct vsr_store_read read = read_of(VSR_LOAD_LOG, sequence, none);
    uint64_t op = next_op();

    read.first = first;
    read.end = end;
    read.max_count = max_count;
    read.max_bytes = max_bytes;
    CHECK(vsr_io_store_load(h.store, op, &read) == VSR_OK);
    return op;
}

static uint64_t load_client(uint64_t sequence, struct vsr_id client)
{
    struct vsr_store_read read = read_of(VSR_LOAD_CLIENT, sequence, client);
    uint64_t op = next_op();

    CHECK(vsr_io_store_load(h.store, op, &read) == VSR_OK);
    return op;
}

static uint64_t load_request(uint64_t sequence, struct vsr_id client)
{
    struct vsr_store_read read = read_of(VSR_LOAD_REQUEST, sequence, client);
    uint64_t op = next_op();

    CHECK(vsr_io_store_load(h.store, op, &read) == VSR_OK);
    return op;
}

/* The next completion must be `op` with `status`; an OK LOAD carries
 * its graph in a lease, returned; any other has neither. */
static const struct vsr_loaded *expect_loaded(uint64_t op, int32_t status,
                                              uint32_t *lease)
{
    struct vsr_io_completion completion;

    CHECK(next_completion(&completion));
    if (completion.op != op || completion.status != status) {
        fprintf(stderr,
                "completion op %" PRIu64 " status %d, expected %" PRIu64
                " status %d\n",
                completion.op, completion.status, op, status);
    }
    CHECK(completion.op == op && completion.status == status);
    if (status != VSR_IO_OK) {
        CHECK(completion.lease == NONE && completion.data == NULL);
        return NULL;
    }
    CHECK(completion.lease < REGIONS && completion.data != NULL);
    CHECK(h.replica->leases[completion.lease].state != 0);
    *lease = completion.lease;
    return completion.data;
}

/* RELEASE of a LOAD lease, as the engine routes it. */
static void release_lease(uint32_t lease)
{
    vsr_io_lease_release(h.replica, lease);
}

/* The entry must be entry `i` of the APPEND of `t`, body included. */
static void check_entry(const struct vsr_entry *entry, const struct txn *t,
                        uint32_t i)
{
    const struct vsr_entry *expected = &t->entries[i];
    const struct vsr_blob *body = entry->body;

    CHECK(entry->op == expected->op && entry->type == VSR_REQUEST_COMMAND);
    CHECK(entry->request.client.hi == expected->request.client.hi &&
          entry->request.client.lo == expected->request.client.lo &&
          entry->request.number == expected->request.number);
    CHECK(body != NULL && body->size == t->blobs[i].size);
    if (body->size > 0) {
        CHECK(body->count == 1 && memcmp(body->spans[0].data, t->bodies[i],
                                         (size_t)body->size) == 0);
    }
}

/* The entry's body bytes are a copy in the lease's slab. */
static void check_copied(const struct vsr_entry *entry, uint32_t lease)
{
    const struct vsr_blob *body = entry->body;
    const unsigned char *at = body->spans[0].data;
    const unsigned char *slab;

    CHECK(h.replica->leases[lease].slab != NONE);
    slab = vsr_io_pool_slab(&h.io->pool, h.replica->leases[lease].slab);
    CHECK(in_pool(at, (size_t)body->size) && at >= slab &&
          at + body->size <= slab + h.io->pool.slab_bytes);
}

/* The base file image: client records written by the test in place of
 * the snapshot module, read by the store through the base slot. */
static void base_file_write(const struct vsr_client_record *records,
                            uint32_t count, uint64_t *offsets)
{
    size_t at = 64; /* Where a header would be. */

    memset(base_image, 0, sizeof(base_image));
    for (uint32_t i = 0; i < count; ++i) {
        size_t bytes =
            vsr_io_codec_clients_record_bytes(records[i].result.data.size);

        CHECK(at + bytes <= sizeof(base_image));
        vsr_io_codec_put_clients_record(&records[i], base_image + at);
        offsets[i] = at;
        at += bytes;
    }
    disk.base_size = at;
    disk.base_slot = BASE_SLOT;
    h.store->base_slot = BASE_SLOT;
}

/* -------------------------------------------------------------------------
 * Inspection of the image and the ring
 * ---------------------------------------------------------------------- */

static const struct vsr_io_extent *newest_extent(void)
{
    CHECK(h.store->extents_count > 0);
    return &h.store
                ->extents[(h.store->extents_head + h.store->extents_count - 1) %
                          h.store->extents_capacity];
}

static uint64_t slot_offset(uint32_t slot)
{
    return 2 * (uint64_t)h.options.block_bytes +
           (uint64_t)slot * h.options.segment_bytes;
}

static void read_superblock(uint32_t copy, struct vsr_io_wire_superblock *out)
{
    CHECK(vsr_io_codec_get_superblock(disk_image +
                                          (size_t)copy * h.options.block_bytes,
                                      h.options.block_bytes, out) == VSR_OK);
}

static void read_header(uint32_t slot, struct vsr_io_wire_segment *fixed)
{
    static unsigned char region_memory[8192];
    struct vsr_io_bump region;
    struct vsr_store_identity identity;
    struct vsr_hard_state hard;
    struct vsr_checkpoint *checkpoint = NULL;

    vsr_io_bump_init(&region, region_memory, sizeof(region_memory));
    CHECK(vsr_io_codec_get_segment(
              disk_image + slot_offset(slot), (size_t)h.header_bytes, &limits,
              &region, fixed, &identity, &hard, &checkpoint) == VSR_OK);
}

/* Scans records from `offset` on the image, checking each against the
 * store's stamps, and returns the last sequence seen; PADs and zero fill
 * skip to the next block. */
static uint64_t scan_records(uint64_t offset, uint64_t end,
                             uint64_t expect_first)
{
    uint64_t expected = expect_first;
    uint64_t last = expect_first - 1;

    while (offset < end) {
        struct vsr_io_cursor cursor;
        struct vsr_io_wire_record header;
        uint32_t kind = 0;

        vsr_io_cursor_init_one(&cursor, disk_image + offset, end - offset);
        CHECK(vsr_io_codec_get_record(&cursor, h.max_record, &header, &kind) ==
              VSR_OK);
        if (kind == VSR_IO_SCAN_END) {
            offset = round_up(offset + 1, BLOCK);
            continue;
        }
        if (kind == VSR_IO_SCAN_PAD) {
            CHECK((offset + header.length) % BLOCK == 0);
            offset += header.length;
            continue;
        }
        CHECK(vsr_io_codec_check_record(&cursor, &header));
        CHECK(header.sequence == expected);
        CHECK(header.generation == h.store->generation);
        CHECK(header.run == h.store->run);
        CHECK(header.length == txns[expected].bytes);
        last = expected;
        expected++;
        offset += header.length;
    }
    return last;
}

/* The ring bytes of the newest record, decoded. */
static void check_ring_record(uint64_t sequence, uint64_t flushed)
{
    const struct txn *t = &txns[sequence];
    struct vsr_io_cursor cursor;
    struct vsr_io_wire_record header;
    uint64_t at = (h.store->head - t->bytes) % h.store->ring_size;
    uint32_t kind = 0;

    vsr_io_cursor_init_one(&cursor, h.store->ring + at, t->bytes);
    CHECK(vsr_io_codec_get_record(&cursor, h.max_record, &header, &kind) ==
          VSR_OK);
    CHECK(kind == VSR_IO_SCAN_RECORD);
    CHECK(vsr_io_codec_check_record(&cursor, &header));
    CHECK(header.sequence == sequence);
    CHECK(header.flushed == flushed);
    CHECK(header.length == t->bytes);
}

/* -------------------------------------------------------------------------
 * Recovery harness: the base file the snapshot module would load, the
 * restart, index snapshots compared after recovery, and the script that
 * builds a log image (the recovery tests start from these).
 * ---------------------------------------------------------------------- */

/* The clients files as the snapshot module would feed them at a base
 * load: per snapshot id, the records of its capture (or a file the test
 * composed) with their offsets; a wanted id without a file is CORRUPT,
 * as a missing file is. `feed` records the last load. */
#define FEEDS 256u

struct base_feed {
    struct vsr_id id; /* Zero: free. */
    struct vsr_client_record records[16];
    uint64_t offsets[16];
    uint32_t count;
};

static struct base_feed feeds[FEEDS];
static struct {
    bool fed; /* A load was wanted and fed since the last recover. */
    int32_t status;
    struct vsr_id id;
    uint64_t sequence;
} feed;

static void feeds_reset(void)
{
    memset(feeds, 0, sizeof(feeds));
    memset(&feed, 0, sizeof(feed));
}

static struct base_feed *feed_of(struct vsr_id id, bool create)
{
    for (uint32_t i = 0; i < FEEDS; ++i) {
        if (feeds[i].id.hi == id.hi && feeds[i].id.lo == id.lo) {
            return &feeds[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (uint32_t i = 0; i < FEEDS; ++i) {
        if (feeds[i].id.hi == 0 && feeds[i].id.lo == 0) {
            feeds[i].id = id;
            return &feeds[i];
        }
    }
    CHECK(false);
    return NULL;
}

/* Acts as the snapshot module for the base load the store wants. */
static void feed_base(void)
{
    const struct base_feed *file;

    CHECK(vsr_io_store_base_wanted(h.store, &feed.id, &feed.sequence));
    feed.fed = true;
    file = feed_of(feed.id, false);
    feed.status = file == NULL ? VSR_IO_CORRUPT : VSR_IO_OK;
    if (feed.status != VSR_IO_OK) {
        vsr_io_store_base_resume(h.store, feed.status);
        return;
    }
    vsr_io_store_base_begin(h.store);
    for (uint32_t i = 0; i < file->count; ++i) {
        const struct vsr_client_record *record = &file->records[i];
        struct vsr_io_wire_client_record wire;

        memset(&wire, 0, sizeof(wire));
        wire.client_hi = record->request.client.hi;
        wire.client_lo = record->request.client.lo;
        wire.number = record->request.number;
        wire.op = record->op;
        wire.length = (uint32_t)record->result.data.size;
        CHECK(vsr_io_store_base_record(h.store, &wire, file->offsets[i]) ==
              VSR_OK);
    }
    vsr_io_store_base_end(h.store, feed.id, feed.sequence);
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
}

/* A capture of the table at the current sequence under snapshot `id`, as
 * the snapshot module does it: every completed record goes to the base
 * file and to the feed, each entry learns its offset. */
static void harness_capture(struct vsr_id id)
{
    struct vsr_io_client_snapshot out[16];
    struct base_feed *file = feed_of(id, true);
    uint32_t count = vsr_io_store_snapshot_clients(h.store, out, 16);
    uint32_t n = 0;

    CHECK(count <= 16);
    for (uint32_t i = 0; i < count; ++i) {
        const struct vsr_io_client_version *record = &out[i].record;
        const struct base_feed *previous;

        if (record->number == 0) {
            continue;
        }
        if (record->sequence != 0) {
            file->records[n] = txns[record->sequence].records[record->index];
        } else {
            bool found = false;

            /* Only the current base file has it. */
            previous = feed_of(h.store->client_base_id, false);
            CHECK(previous != NULL);
            for (uint32_t j = 0; j < previous->count; ++j) {
                if (previous->records[j].request.client.hi == out[i].id.hi &&
                    previous->records[j].request.client.lo == out[i].id.lo) {
                    file->records[n] = previous->records[j];
                    found = true;
                }
            }
            CHECK(found);
        }
        CHECK(file->records[n].request.number == record->number);
        n++;
    }
    file->count = n;
    base_file_write(file->records, n, file->offsets);
    for (uint32_t i = 0; i < n; ++i) {
        vsr_io_store_capture_offset(h.store, file->records[i].request.client,
                                    file->offsets[i]);
    }
    vsr_io_store_capture_end(h.store, id, h.store->readable);
}

/* The disk model after a recovery: the blocks the store may write again
 * lose their never-rewrite bit (every free slot; the current slot from
 * where writing resumes), every other block of a live slot keeps it. */
static void disk_after_recovery(void)
{
    memset(disk.once, 0, sizeof(disk.once));
    memset(disk.again, 0, sizeof(disk.again));
    for (uint32_t slot = 0; slot < h.store->slots; ++slot) {
        const struct vsr_io_segment *segment = &h.store->segments[slot];
        uint64_t first = slot_offset(slot) / BLOCK;
        uint64_t count = h.options.segment_bytes / BLOCK;

        if (segment->number == 0) {
            continue;
        }
        if (slot == h.store->current) {
            CHECK(h.store->file_head >= slot_offset(slot) + h.header_bytes);
            count = (h.store->file_head - slot_offset(slot)) / BLOCK;
        }
        memset(disk.once + first, 1, count);
    }
}

/* Opens the log under `mode` and drives the recovery to its completion,
 * standing in for the snapshot module when the anchor's file is wanted.
 * Returns the RECOVERY load's status, with the row and its lease when
 * OK. */
static int32_t harness_recover(uint32_t mode, const struct vsr_loaded **loaded,
                               uint32_t *lease)
{
    struct vsr_store_read read;
    struct vsr_io_completion completion;
    uint64_t op = next_op();

    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    feed.fed = false;
    vsr_io_store_open(h.store, mode, &h.identity, op, &read);
    CHECK(h.store->state == VSR_IO_STORE_OPENING);
    harness_run();
    if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
        feed_base();
        harness_run();
    }
    CHECK(next_completion(&completion));
    CHECK(completion.op == op);
    *loaded = NULL;
    *lease = NONE;
    if (completion.status == VSR_IO_OK) {
        CHECK(completion.lease < REGIONS && completion.data != NULL);
        *loaded = completion.data;
        *lease = completion.lease;
    } else {
        CHECK(completion.lease == NONE && completion.data == NULL);
    }
    expect_no_completion();
    if (h.store->state == VSR_IO_STORE_READY) {
        disk_after_recovery();
    } else {
        CHECK(h.store->state == VSR_IO_STORE_FAILED);
    }
    return completion.status;
}

/* An index snapshot, taken after every scripted sequence and compared
 * with the state recovered at that sequence. */
#define SNAP_OPS 256u
#define SNAP_CLIENTS 16u
#define SNAPSHOTS 512u

struct snap_client {
    struct vsr_id id;
    uint64_t number;
    uint64_t op;
    uint64_t retained;
};

struct snapshot {
    uint64_t log_begin;
    uint64_t log_end;
    uint64_t clients_sequence;
    uint64_t anchor_op;
    uint64_t hard_view;
    uint64_t hard_committed;
    struct vsr_id anchor_id;
    struct vsr_id client_base_id;
    struct vsr_store_identity identity;
    struct snap_client clients[SNAP_CLIENTS];
    struct vsr_io_op_ref ops[SNAP_OPS]; /* [log_begin, log_end) */
    uint32_t hard_role;
    uint32_t manifest_size;
    uint32_t ops_count;
    uint32_t clients_count;
    bool taken;
    bool identity_set;
    unsigned char manifest[64];
};

static struct snapshot snapshots[SNAPSHOTS];

static const struct vsr_io_op_ref *op_ref(uint64_t op);
static const struct vsr_io_client *client_of(struct vsr_id id);

static void snapshot_take(void)
{
    struct snapshot *s;

    CHECK(h.store->readable < SNAPSHOTS);
    s = &snapshots[h.store->readable];
    memset(s, 0, sizeof(*s));
    s->taken = true;
    s->identity_set = h.store->identity_set;
    s->identity = h.store->identity;
    s->log_begin = h.store->log_begin;
    s->log_end = h.store->log_end;
    s->clients_sequence = h.store->clients_sequence;
    s->anchor_id = h.store->anchor.id;
    s->anchor_op = h.store->anchor.op;
    s->client_base_id = h.store->client_base_id;
    s->hard_view = h.store->hard.view;
    s->hard_committed = h.store->hard.committed;
    s->hard_role = h.store->hard.role;
    s->manifest_size = (uint32_t)h.store->anchor.manifest.size;
    CHECK(s->manifest_size <= sizeof(s->manifest));
    for (uint32_t i = 0; i < h.store->anchor.manifest.count; ++i) {
        memcpy(s->manifest, h.store->anchor.manifest.spans[i].data,
               h.store->anchor.manifest.spans[i].size);
    }
    CHECK(s->log_end - s->log_begin <= SNAP_OPS);
    for (uint64_t op = s->log_begin; op < s->log_end; ++op) {
        const struct vsr_io_op_ref *ref = op_ref(op);

        if (ref->op == op) {
            s->ops[s->ops_count] = *ref;
        } else {
            memset(&s->ops[s->ops_count], 0, sizeof(s->ops[0]));
        }
        s->ops_count++;
    }
    for (uint32_t i = 0; i < h.store->clients_capacity; ++i) {
        const struct vsr_io_client *entry = &h.store->clients[i];
        struct snap_client *c;

        if (entry->id.hi == 0 && entry->id.lo == 0) {
            continue;
        }
        CHECK(s->clients_count < SNAP_CLIENTS);
        c = &s->clients[s->clients_count++];
        c->id = entry->id;
        c->number = entry->current.number;
        c->op = entry->current.op;
        c->retained = entry->retained;
    }
}

/* The recovered indexes must agree with the snapshot of `sequence` on
 * the live log, every client's record and retained entry, and the
 * logical state; the client base must honour its invariant. A recovered
 * store serves no older revision, so it keeps no version and no op below
 * log_begin, whatever the snapshot's store did. */
static void snapshot_check(uint64_t sequence)
{
    const struct snapshot *s = &snapshots[sequence];

    CHECK(s->taken && h.store->readable == sequence);
    CHECK(h.store->identity_set == s->identity_set);
    CHECK(memcmp(&h.store->identity, &s->identity, sizeof(s->identity)) == 0);
    CHECK(h.store->log_begin == s->log_begin);
    CHECK(h.store->log_end == s->log_end);
    CHECK(h.store->retained_begin == s->log_begin);
    CHECK(h.store->versions_count == 0);
    CHECK(h.store->clients_sequence <= s->clients_sequence);
    CHECK(h.store->anchor.id.hi == s->anchor_id.hi &&
          h.store->anchor.id.lo == s->anchor_id.lo);
    CHECK(h.store->anchor.op == s->anchor_op);
    CHECK(h.store->anchor.manifest.size == s->manifest_size);
    if (s->manifest_size > 0) {
        CHECK(h.store->anchor.manifest.count == 1 &&
              memcmp(h.store->anchor.manifest.spans[0].data, s->manifest,
                     s->manifest_size) == 0);
    }
    CHECK(h.store->client_base_id.hi == s->client_base_id.hi &&
          h.store->client_base_id.lo == s->client_base_id.lo);
    CHECK(h.store->hard.view == s->hard_view &&
          h.store->hard.committed == s->hard_committed &&
          h.store->hard.role == s->hard_role);
    CHECK((h.store->hard.epoch != NULL) == s->identity_set);
    for (uint32_t i = 0; i < s->ops_count; ++i) {
        const struct vsr_io_op_ref *expected = &s->ops[i];
        const struct vsr_io_op_ref *ref = op_ref(s->log_begin + i);

        if (expected->op == 0) {
            CHECK(ref->op != s->log_begin + i);
            continue;
        }
        if (ref->op != expected->op || ref->sequence != expected->sequence) {
            fprintf(stderr,
                    "snapshot %" PRIu64 ": op %" PRIu64 " sequence %" PRIu64
                    " recovered as op %" PRIu64 " sequence %" PRIu64 "\n",
                    sequence, expected->op, expected->sequence, ref->op,
                    ref->sequence);
        }
        CHECK(ref->op == expected->op && ref->sequence == expected->sequence);
        CHECK(ref->offset == expected->offset &&
              ref->length == expected->length);
        CHECK(ref->change == expected->change && ref->index == expected->index);
        CHECK(ref->client.hi == expected->client.hi &&
              ref->client.lo == expected->client.lo);
    }
    for (uint32_t i = 0; i < s->clients_count; ++i) {
        const struct snap_client *expected = &s->clients[i];
        const struct vsr_io_client *entry = client_of(expected->id);

        if (expected->number == 0 && expected->retained == 0) {
            continue; /* An in-flight entry: the crash forgot it. */
        }
        CHECK(entry != NULL);
        if (entry->current.number != expected->number ||
            entry->current.op != expected->op) {
            fprintf(stderr,
                    "snapshot %" PRIu64 ": client %" PRIx64 " number %" PRIu64
                    " op %" PRIu64 " recovered as number %" PRIu64
                    " op %" PRIu64 " (sequence %" PRIu64
                    ", base offset %" PRIu64 ")\n",
                    sequence, expected->id.hi, expected->number, expected->op,
                    entry->current.number, entry->current.op,
                    entry->current.sequence, entry->base_offset);
        }
        CHECK(entry->current.number == expected->number &&
              entry->current.op == expected->op);
        CHECK(entry->retained == expected->retained);
    }
    for (uint32_t i = 0; i < h.store->clients_capacity; ++i) {
        const struct vsr_io_client *entry = &h.store->clients[i];
        bool found = false;

        if (entry->id.hi == 0 && entry->id.lo == 0) {
            continue;
        }
        for (uint32_t j = 0; j < s->clients_count; ++j) {
            if (s->clients[j].id.hi == entry->id.hi &&
                s->clients[j].id.lo == entry->id.lo) {
                found = true;
            }
        }
        CHECK(found);
        /* The base invariant: a record at or below the base is in the
         * file. */
        if (entry->current.number != 0 &&
            entry->current.sequence <= h.store->client_base) {
            CHECK(entry->base_offset != UINT64_MAX);
        }
    }
}

/* The script: a deterministic transaction per sequence covering every
 * change type at a fixed cadence (a TRUNCATE at 0, a TRIM at 3, CLIENTS
 * at 5, HARD_STATE at 7, a client's APPEND at 8, plain APPENDs
 * otherwise), with an own capture at 1 before the PUBLISH at 2 of every
 * ten sequences from 12. The recovery tests may run it to any length to
 * build a log image. */
#define SCRIPT_LENGTH 44u

static const struct vsr_id script_a = {0xA, 1};
static const struct vsr_id script_b = {0xB, 1};

static struct vsr_id script_snapshot(uint64_t publish_sequence)
{
    struct vsr_id id = {0x50 + publish_sequence / 10, 1};

    return id;
}

/* The log begin after the transactions below `sequence`. */
static uint64_t log_begin_before(uint64_t sequence)
{
    uint64_t begin = 1;

    for (uint64_t q = 1; q < sequence; ++q) {
        const struct txn *t = &txns[q];

        for (uint32_t i = 0; i < t->store.count; ++i) {
            const struct vsr_change *change = &t->store.changes[i];

            if (change->type == VSR_STORE_TRIM) {
                begin = change->first;
            } else if (change->type == VSR_STORE_RESTORE_CHECKPOINT) {
                begin = t->checkpoint.op + 1;
            }
        }
    }
    return begin;
}

static const struct txn *script_txn(uint64_t sequence)
{
    uint64_t begin = log_begin_before(sequence);
    uint64_t end = log_end_before(sequence);
    struct vsr_id ids[2];
    uint64_t numbers[2] = {sequence, sequence};
    uint64_t ops[2] = {end > 1 ? end - 1 : 1, end > 1 ? end - 1 : 1};

    ids[0] = (sequence / 10) % 2 == 0 ? script_a : script_b;
    ids[1] = script_b;
    if (sequence == 1) {
        return txn_identity(1, VSR_MEMBER_FULL);
    }
    if (sequence == 2) {
        numbers[0] = 1;
        numbers[1] = 1;
        ids[0] = script_a;
        return txn_clients(2, 2, ids, numbers, ops, 8);
    }
    if (sequence % 10 == 2 && sequence >= 12) {
        return txn_publish(sequence, script_snapshot(sequence), end - 1);
    }
    switch (sequence % 10) {
    case 0:
        if (end - 1 > begin) {
            return txn_truncate(sequence, end - 1, 1, 24);
        }
        break;
    case 3:
        if (end > begin + 1) {
            return txn_trim(sequence, end - 1);
        }
        break;
    case 5:
        return txn_clients(sequence, 1, ids, numbers, ops, 16);
    case 7:
        return txn_hard(sequence, VSR_MEMBER_FULL);
    case 8:
        return txn_append_client(sequence, 1 + (uint32_t)(sequence % 3), 32,
                                 ids[0], sequence * 4);
    default:
        break;
    }
    return txn_append(sequence, 1 + (uint32_t)(sequence % 4),
                      (size_t)(sequence * 37 % 200));
}

/* Runs the script from `from` to `to`: each transaction submitted and
 * driven to completion, writes included (a base load fed when wanted); a
 * SYNC every fourth sequence; RECLAIM of the sequence after each (so
 * slots free); the capture before a PUBLISH; an index snapshot after
 * each. */
static void script_run(uint64_t from, uint64_t to)
{
    for (uint64_t sequence = from; sequence <= to; ++sequence) {
        uint64_t op;

        if (sequence % 10 == 1 && sequence >= 11) {
            harness_capture(script_snapshot(sequence + 1));
        }
        op = submit(script_txn(sequence));
        harness_run();
        if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
            /* A PUBLISH after a restart: the capture is not remembered,
             * so the file is loaded as the snapshot module would. */
            feed_base();
            harness_run();
        }
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->readable == sequence);
        if (sequence % 4 == 0) {
            op = submit_sync(sequence);
            harness_run();
            expect_completion(op, VSR_IO_OK);
        }
        op = submit_reclaim(sequence);
        expect_completion(op, VSR_IO_OK);
        harness_run();
        expect_no_completion();
        snapshot_take();
    }
}

/* The configuration the script runs in: slots of a few records (each
 * written on its own, so padded to a block), three of them at most (one
 * by growth), a ring that wraps every few records, a write-behind hold
 * of two blocks. */
/* After harness_open: the store adds no slot before allow_growth. It would ask
 * for one long before a STORE needs it (decisions/log-room). */
static void hold_growth(const struct config *c)
{
    h.store->options.max_segments = c->segments;
}

static void allow_growth(const struct config *c)
{
    CHECK(h.store->growth == 0 && h.store->slots == c->segments);
    h.store->options.max_segments = c->max_segments;
}

static struct config script_config(uint8_t sync_mode)
{
    struct config c = base_config();
    uint64_t header_bytes;
    uint64_t max_record;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 2 * max_record, BLOCK);
    c.segments = 3;
    c.max_segments = 3;
    c.write_behind_bytes = 2 * BLOCK;
    c.cache_bytes = round_up(c.write_behind_bytes + 2 * max_record +
                                 2 * header_bytes + BLOCK,
                             BLOCK);
    c.sync_mode = sync_mode;
    return c;
}

/* The snapshot id of the latest PUBLISH at or below `sequence`, or zero. */
static struct vsr_id script_anchor(uint64_t sequence)
{
    struct vsr_id none = {0, 0};

    if (sequence < 12) {
        return none;
    }
    return script_snapshot((sequence - 12) / 10 * 10 + 12);
}

/* -------------------------------------------------------------------------
 * Tests
 * ---------------------------------------------------------------------- */

static int check_of(const struct vsr_io_store_options *o)
{
    return vsr_io_store_check(o, &limits, SLAB_BYTES);
}

static void test_check(void)
{
    struct config c = base_config();
    struct vsr_io_store_options base;
    struct vsr_io_store_options o;
    struct vsr_limits huge;
    struct vsr_limits smaller;
    struct vsr_limits larger;
    struct vsr_limits exact;
    size_t segment_limit = 0;
    size_t bytes = 0;
    size_t alignment = 0;
    size_t tail_bytes = 0;
    size_t tail_alignment = 0;
    uint64_t header_bytes;
    uint64_t max_record;
    uint64_t exact_record = 0;
    uint64_t exact_header;
    uint64_t minimum;

    c.segments = c.max_segments = 256; /* test_check_room has the fewest. */
    base = store_options(&c);
    derive(&header_bytes, &max_record);
    CHECK(check_of(&base) == VSR_OK);
    CHECK(vsr_io_store_check(NULL, &limits, SLAB_BYTES) == VSR_EINVAL);
    CHECK(vsr_io_store_check(&base, NULL, SLAB_BYTES) == VSR_EINVAL);
    /* Geometry. */
    o = base;
    o.block_bytes = 256;
    CHECK(check_of(&o) == VSR_EINVAL);
    o.block_bytes = 768;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.segment_bytes += 8;
    CHECK(check_of(&o) == VSR_EINVAL);
    o.segment_bytes = 0;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.cache_bytes += 8;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.direct_io = 2;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.sync_mode = 2;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.reserved[3] = 1;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.sync_delay_ns = VSR_NO_DEADLINE;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.flush_interval_ns = VSR_NO_DEADLINE;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.inflight_writes = 0;
    CHECK(check_of(&o) == VSR_EINVAL);
    o = base;
    o.max_clients = 0;
    CHECK(check_of(&o) == VSR_EINVAL);
    /* Capacities. */
    o = base;
    o.segments = 1;
    CHECK(check_of(&o) == VSR_ELIMIT);
    o = base;
    o.max_segments = o.segments - 1;
    CHECK(check_of(&o) == VSR_ELIMIT);
    o = base;
    o.max_entries = limits.batch_entries - 1;
    CHECK(check_of(&o) == VSR_ELIMIT);
    o.max_entries = limits.batch_entries;
    CHECK(check_of(&o) == VSR_OK);
    /* A record fits a slab less two blocks. */
    CHECK(vsr_io_store_check(&base, &limits,
                             (uint32_t)(max_record + 2 * BLOCK)) == VSR_OK);
    CHECK(vsr_io_store_check(&base, &limits,
                             (uint32_t)(max_record + 2 * BLOCK - 1)) ==
          VSR_ELIMIT);
    /* A record fits a segment after its header, and leaves some of it. */
    o = base;
    o.segment_bytes = round_up(header_bytes + max_record, BLOCK) + 2 * BLOCK;
    CHECK(check_of(&o) == VSR_OK);
    o.segment_bytes = round_up(header_bytes + max_record, BLOCK);
    CHECK(check_of(&o) == VSR_ELIMIT);
    o.segment_bytes = round_up(header_bytes + max_record, BLOCK) - BLOCK;
    CHECK(check_of(&o) == VSR_ELIMIT);
    /* The ring rule of decisions/tail-ring, exactly: nothing else adds to
     * it, the core's pinned payload bound least of all. Limits whose
     * record limit makes the sum a multiple of the block let the ring have
     * exactly that size. */
    exact = limits;
    for (uint32_t extra = 0; extra < 4 * BLOCK; extra += 8) {
        uint64_t record = 0;

        exact.message_bytes = limits.message_bytes + extra;
        CHECK(vsr_io_codec_record_limit(&exact, &record) == VSR_OK);
        if (2 * record % BLOCK == 0) {
            break;
        }
    }
    CHECK(vsr_io_codec_record_limit(&exact, &exact_record) == VSR_OK &&
          vsr_io_codec_segment_limit(&exact, &segment_limit) == VSR_OK);
    CHECK(2 * exact_record % BLOCK == 0);
    exact_header = round_up(segment_limit, BLOCK);
    o = base;
    o.segment_bytes = round_up(exact_header + 4 * exact_record, BLOCK);
    minimum =
        o.write_behind_bytes + 2 * exact_record + 2 * exact_header + BLOCK;
    o.cache_bytes = minimum;
    CHECK(vsr_io_store_check(&o, &exact, SLAB_BYTES) == VSR_OK);
    smaller = exact;
    smaller.pinned_payload_bytes = exact.pinned_payload_bytes / 2;
    CHECK(vsr_io_store_check(&o, &smaller, SLAB_BYTES) == VSR_OK);
    larger = exact;
    larger.pinned_payload_bytes = 16 * exact.pinned_payload_bytes;
    CHECK(vsr_io_store_check(&o, &larger, SLAB_BYTES) == VSR_OK);
    o.cache_bytes = minimum - BLOCK;
    CHECK(vsr_io_store_check(&o, &exact, SLAB_BYTES) == VSR_ELIMIT);
    CHECK(vsr_io_store_check(&o, &smaller, SLAB_BYTES) == VSR_ELIMIT);
    CHECK(vsr_io_store_check(&o, &larger, SLAB_BYTES) == VSR_ELIMIT);
    o = base;
    o.write_behind_bytes += BLOCK;
    CHECK(check_of(&o) == VSR_ELIMIT);
    /* Executor lengths (decisions/no-split-writes). */
    o = base;
    o.segment_bytes = round_up(UINT32_MAX - 2 * BLOCK + 1, BLOCK);
    o.cache_bytes = UINT64_C(1) << 40;
    CHECK(check_of(&o) == VSR_ELIMIT);
    o = base;
    o.write_behind_bytes = UINT64_C(1) << 30;
    o.cache_bytes = UINT64_C(1) << 40;
    CHECK(check_of(&o) == VSR_ELIMIT);
    /* Sizes. */
    CHECK(vsr_io_store_size(&base, &limits, &bytes, &alignment, &tail_bytes,
                            &tail_alignment) == VSR_OK);
    CHECK(bytes > 0 && alignment >= 8 && tail_bytes == base.cache_bytes + 1024);
    CHECK(tail_alignment == PAGE);
    CHECK(vsr_io_store_size(NULL, &limits, &bytes, &alignment, &tail_bytes,
                            &tail_alignment) == VSR_EINVAL);
    o = base;
    o.segment_bytes = 8;
    CHECK(vsr_io_store_size(&o, &limits, &bytes, &alignment, &tail_bytes,
                            &tail_alignment) == VSR_EINVAL);
    huge = limits;
    huge.manifest_bytes = UINT64_MAX; /* The state copies overflow. */
    CHECK(vsr_io_store_size(&base, &huge, &bytes, &alignment, &tail_bytes,
                            &tail_alignment) == VSR_ELIMIT);
}

/* -------------------------------------------------------------------------
 * The log's room (decisions/log-room)
 *
 * With the limits and blocks of 512 bytes of these tests, worked out by hand
 * from docs/design/io/store-format.md, "Record", with a 64-byte hard state:
 * a record without entries, results or manifest has at most 2096 bytes,
 * 2560 in whole blocks. One entry adds 328 + 256, for 2680 bytes (3072
 * rounded), including when it is stored again. One result adds 40 + 64,
 * for 2200 bytes (2560 rounded). An entry costs 3072, a copy 3072, then
 * 2560 for the commitment and 2560 for the result: 11264. An open op owes
 * the last three, 8192. Kept back are 16 records and two manifests of 64
 * bytes: 40960 + 1024 = 41984. The largest record has 4976 bytes and the
 * header 1536; subtract those and a block (7024 bytes) from segment_bytes
 * for what a slot surely takes. Open are at most (slots - 1) * that, less
 * 41984, over 11264: with 4 slots of 57344, 9.
 * ---------------------------------------------------------------------- */

/* The costs of those limits, as worked out above. */
static void test_costs(void)
{
    struct config c = base_config();

    c.segment_bytes = 57344;
    c.segments = c.max_segments = 4;
    harness_open(&c);
    CHECK(h.max_record == 4976 && h.header_bytes == 1536);
    CHECK(h.store->costs.record == 2560);
    CHECK(h.store->costs.copy == 3072);
    CHECK(h.store->costs.apply == 5120);
    CHECK(h.store->costs.entry == 11264);
    CHECK(h.store->costs.reserve == 41984);
    CHECK(h.store->costs.usable == 50320);
    harness_close();
}

/* The fewest slots of an attach: those but one take an entry and what is kept
 * back, 53248 bytes. A slot that only a growth would add doesn't count. */
static void test_check_room(void)
{
    static const struct {
        uint64_t segment_bytes;
        uint32_t segments;
        uint32_t max_segments;
        int rc;
    } cases[] = {
        {60416, 2, 2, VSR_OK},     /* 53392 */
        {59904, 2, 2, VSR_ELIMIT}, /* 52880 */
        {59904, 2, 9, VSR_ELIMIT},
        {59904, 3, 3, VSR_OK},
        {33792, 3, 3, VSR_OK},     /* 2 * 26768 = 53536 */
        {33280, 3, 3, VSR_ELIMIT}, /* 2 * 26256 = 52512 */
        {33280, 4, 4, VSR_OK},
        {7168, 371, 371, VSR_OK},       /* 370 * 144 = 53280 */
        {7168, 370, 371, VSR_ELIMIT},   /* 369 * 144 = 53136 */
        {6656, 1000, 1000, VSR_ELIMIT}, /* Less than nothing. */
    };
    struct config c = base_config();

    for (size_t i = 0; i < ARRAY_COUNT(cases); ++i) {
        c.segment_bytes = cases[i].segment_bytes;
        c.segments = cases[i].segments;
        c.max_segments = cases[i].max_segments;
        {
            struct vsr_io_store_options o = store_options(&c);

            CHECK(check_of(&o) == cases[i].rc);
        }
    }
}

struct room_slot {
    uint32_t phase;
    uint64_t used;
};

struct room_case {
    struct room_slot slots[4]; /* Of 57344 bytes; HEADER or OPEN: current. */
    uint32_t count;
    uint64_t log_end;
    uint64_t results;
    uint64_t committed;
    uint32_t role;
    uint32_t max_entries;
    uint64_t retained_begin;
    uint64_t room;
};

/* The store of `c`, READY, with its log as the case has it. */
static void room_set(const struct room_case *c)
{
    struct vsr_io_store *store = h.store;

    store->slots = c->count;
    store->current = NONE;
    for (uint32_t i = 0; i < c->count; ++i) {
        store->segments[i].phase = c->slots[i].phase;
        store->segments[i].used = c->slots[i].used;
        if (c->slots[i].phase == VSR_IO_SEGMENT_OPEN ||
            c->slots[i].phase == VSR_IO_SEGMENT_HEADER) {
            store->current = i;
        }
    }
    store->log_end = c->log_end;
    store->results_through = c->results;
    store->hard.committed = c->committed;
    store->hard.role = c->role;
    store->options.max_entries = c->max_entries;
    store->retained_begin = c->retained_begin;
}

static struct config room_config(void)
{
    struct config c = base_config();

    c.segment_bytes = 57344;
    c.segments = c.max_segments = 4;
    return c;
}

static void test_room_cases(void)
{
#define FULL VSR_MEMBER_FULL
#define FREE {VSR_IO_SEGMENT_FREE, 0}
#define SEALED {VSR_IO_SEGMENT_SEALED, 57000}
    static const struct room_case cases[] = {
        /* A new log: 55808 of the current slot and 3 * 50320, less 41984:
         * 164784, which is 14.6 entries, but no more than 9 are open. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE, FREE},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         9},
        {{{VSR_IO_SEGMENT_HEADER, 1536}, FREE, FREE, FREE},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         9},
        /* Nothing but the current slot: 55808 - 41984 = 13824. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, SEALED, SEALED, SEALED},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         1},
        /* 48640 - 41984 = 6656 is less than an entry. */
        {{{VSR_IO_SEGMENT_OPEN, 8704}, SEALED, SEALED, SEALED},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         0},
        /* A slot being freed is as good as a free one, whatever it waits for:
         * 2 * 50320 - 41984 = 58656. */
        {{{VSR_IO_SEGMENT_OPEN, 57000},
          {VSR_IO_SEGMENT_FREEING, 0},
          {VSR_IO_SEGMENT_FLUSHING, 0},
          SEALED},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         5},
        /* The rest of the current slot counts while the largest record fits
         * behind the last block: 5632 do, and 5632 + 50320 - 41984 = 13968... */
        {{{VSR_IO_SEGMENT_OPEN, 51700}, FREE, SEALED, SEALED},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         1},
        /* ...and 5120 don't: 50320 - 41984 = 8336. */
        {{{VSR_IO_SEGMENT_OPEN, 51713}, FREE, SEALED, SEALED},
         4,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         0},
        /* A slot that the log hasn't got yet is none: 50320 - 41984 again. */
        {{{VSR_IO_SEGMENT_OPEN, 57000}, FREE, SEALED},
         3,
         1,
         0,
         0,
         FULL,
         4096,
         1,
         0},
        /* Ops 6 to 10 have no result yet, and owe 8192 each: 123824, which is
         * 10.9 entries, but 9 - 5 more may be open... */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE, FREE},
         4,
         11,
         5,
         10,
         FULL,
         4096,
         1,
         4},
        /* ...and with one free slot, 55808 + 50320 - 41984 - 40960 = 23184. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, SEALED, SEALED},
         4,
         11,
         5,
         10,
         FULL,
         4096,
         1,
         2},
        /* A witness stores no result, but the commitment of ops 9 and 10 and
         * a copy, 5632 each: 153520, 13.6 entries, and 9 - 2 open. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE, FREE},
         4,
         11,
         5,
         8,
         VSR_MEMBER_WITNESS,
         4096,
         1,
         7},
        /* With 3 slots, (2 * 50320 - 41984) / 11264: 5 may be open, and ops 6
         * to 10 are. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE},
         3,
         11,
         5,
         10,
         FULL,
         4096,
         1,
         0},
        /* max_entries over those retained, not those of the log. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE, FREE},
         4,
         11,
         10,
         10,
         FULL,
         12,
         1,
         2},
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE, FREE},
         4,
         11,
         10,
         10,
         FULL,
         12,
         5,
         6},
        {{{VSR_IO_SEGMENT_OPEN, 1536}, FREE, FREE, FREE},
         4,
         11,
         10,
         10,
         FULL,
         10,
         1,
         0},
        /* What the log owes is more than it takes. */
        {{{VSR_IO_SEGMENT_OPEN, 1536}, SEALED, SEALED, SEALED},
         4,
         11,
         5,
         10,
         FULL,
         4096,
         1,
         0},
    };
#undef FULL
#undef FREE
#undef SEALED
    const struct config c = room_config();

    for (size_t i = 0; i < ARRAY_COUNT(cases); ++i) {
        uint64_t room;

        harness_open(&c);
        CHECK(vsr_io_store_entry_room(h.store) == 0); /* Not READY. */
        CHECK(!vsr_io_store_client_room(h.store, &room));
        harness_start(VSR_START_NEW);
        room_set(&cases[i]);
        room = vsr_io_store_entry_room(h.store);
        if (room != cases[i].room) {
            fprintf(stderr, "case %zu: room %" PRIu64 "\n", i, room);
            CHECK(false);
        }
        harness_close();
    }
}

/* The STOREs that wait are off the room, with what they leave to store, and
 * the clients of those are the core's to count. */
static void test_room_held(void)
{
    static const struct room_case log = {{{VSR_IO_SEGMENT_OPEN, 1536},
                                          {VSR_IO_SEGMENT_FREE, 0},
                                          {VSR_IO_SEGMENT_SEALED, 57000},
                                          {VSR_IO_SEGMENT_SEALED, 57000}},
                                         4,
                                         11,
                                         10,
                                         10,
                                         VSR_MEMBER_FULL,
                                         4096,
                                         1,
                                         1};
    const struct config c = room_config();
    struct vsr_id client = {0xC, 1};
    uint64_t number = 1;
    uint64_t last = 12;
    struct txn *t;
    uint64_t room = 7;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    room_set(&log);
    /* 55808 + 50320 - 41984 = 64144. */
    CHECK(vsr_io_store_entry_room(h.store) == 5);
    CHECK(vsr_io_store_client_room(h.store, &room) && room == 8);
    /* Two small entries, 2 * 8192 that they owe, and their record in whole
     * blocks. */
    t = txn_begin(1);
    txn_entries(t, 11, 2, 8, client, 1);
    (void)txn_finish(t);
    CHECK(t->bytes <= 512);
    h.store->stores[0] =
        (struct vsr_io_pending_store){90, &t->store, 1, t->bytes};
    h.store->stores_head = 0;
    h.store->stores_count = 1;
    CHECK(vsr_io_store_entry_room(h.store) == 4); /* 47248 */
    CHECK(!vsr_io_store_client_room(h.store, &room) && room == 8);
    /* Their results: no op is left without one, and 63120 are left. */
    t = txn_begin(2);
    txn_clients(2, 1, &client, &number, &last, 16);
    CHECK(txns[2].bytes <= 512);
    h.store->stores[1] =
        (struct vsr_io_pending_store){91, &txns[2].store, 2, txns[2].bytes};
    h.store->stores_count = 2;
    h.store->costs.entry = 63120 / 7; /* The sharper edge of the two. */
    CHECK(vsr_io_store_entry_room(h.store) == 7);
    h.store->costs.entry = 63120 / 7 + 1;
    CHECK(vsr_io_store_entry_room(h.store) == 6);
    h.store->stores_count = 0;
    CHECK(vsr_io_store_client_room(h.store, &room) && room == 8);
    /* One that failed holds no request back: the next STORE tells. */
    h.store->state = VSR_IO_STORE_FAILED;
    CHECK(vsr_io_store_entry_room(h.store) == UINT64_MAX);
    h.store->state = VSR_IO_STORE_READY;
    harness_close();
}

/* The model of the log that test_room_fits fills: each record behind the last
 * whole block, or in the next slot. False once there is none. */
struct room_log {
    uint64_t used;
    uint32_t slots; /* That may be taken yet. */
};

static bool room_pack(struct room_log *log, uint64_t bytes)
{
    const uint64_t at = round_up(log->used, 512);

    if (at + bytes <= 57344) {
        log->used = at + bytes;
        return true;
    }
    if (log->slots == 0) {
        return false;
    }
    log->slots--;
    log->used = 1536 + bytes;
    return true;
}

static uint64_t room_random(uint64_t *state, uint64_t below)
{
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state % below;
}

/* Whenever the room is 1 or more, one more entry with all its records fits, and
 * as many as the room says, with those that the log still owes and then a
 * checkpoint's, with no slot freed and none added. The records are the largest
 * there are, or several in one, up to the largest record. */
static void test_room_fits(void)
{
    static const uint64_t seeds[] = {1, 0x604, 0x9E3779B97F4A7C15};
    const struct config c = room_config();
    uint32_t tight = 0;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    for (size_t k = 0; k < ARRAY_COUNT(seeds); ++k) {
        uint64_t state = seeds[k];

        for (uint32_t run = 0; run < 20000; ++run) {
            struct room_case now = {.log_end = 30,
                                    .committed = 29,
                                    .role = VSR_MEMBER_FULL,
                                    .max_entries = 4096,
                                    .retained_begin = 1};
            uint64_t records[160];
            uint32_t count = 0;
            uint32_t owed = (uint32_t)room_random(&state, 12);
            struct room_log log;
            uint64_t room;

            now.count = 4;
            log.slots = (uint32_t)room_random(&state, 4);
            log.used = 1536 + room_random(&state, 57344 - 1536 + 1);
            now.results = 29 - owed;
            now.slots[0] = (struct room_slot){VSR_IO_SEGMENT_OPEN, log.used};
            for (uint32_t i = 1; i < 4; ++i) {
                now.slots[i].phase =
                    i <= log.slots
                        ? (uint32_t[]){VSR_IO_SEGMENT_FREE,
                                       VSR_IO_SEGMENT_FREEING,
                                       VSR_IO_SEGMENT_FLUSHING}[i - 1]
                        : (uint32_t)VSR_IO_SEGMENT_SEALED;
            }
            room_set(&now);
            room = vsr_io_store_entry_room(h.store);
            if (room == 0) {
                continue;
            }
            tight += room == 1 ? 1 : 0;
            CHECK(room <= 9); /* At most 9 open ops with these slots. */
            for (uint64_t i = 0; i < room; ++i) {
                records[count++] = 2680;
            }
            for (uint64_t i = 0; i < owed + room; ++i) {
                records[count++] = 2096;
                records[count++] = 2200;
            }
            for (uint32_t i = 0; i < 16; ++i) {
                records[count++] = i < 2 ? 2096 + 64 : 2096;
            }
            CHECK(count <= ARRAY_COUNT(records));
            while (count > 0) {
                uint32_t at = (uint32_t)room_random(&state, count);
                uint64_t bytes = records[at];

                records[at] = records[--count];
                while (count > 0 && bytes + records[count - 1] <= 4976 &&
                       room_random(&state, 3) == 0) {
                    bytes += records[--count];
                }
                CHECK(room_pack(&log, bytes));
            }
        }
    }
    CHECK(tight > 1000);
    harness_close();
}

/* Creation (decisions/log-created-aside): the directory, the probe of
 * `log`, the listing that finds no earlier store's files, `log.tmp`, one FALLOCATE per slot, both superblocks, the first
 * header, the file's flush, the rename, the directory's. NOT_FOUND and READY
 * after the last, in both sync modes. */
static void create_records(uint8_t sync_mode)
{
    struct config c = base_config();
    struct vsr_store_read read;
    struct vsr_io_wire_superblock a;
    struct vsr_io_wire_superblock b;
    struct vsr_io_wire_segment header;
    struct vsr_io_store_status status;
    uint64_t op;
    uint32_t at;

    c.sync_mode = sync_mode;
    harness_open(&c);
    CHECK(h.store->dir_slot == NONE);
    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    op = next_op();
    vsr_io_store_open(h.store, VSR_START_NEW, &h.identity, op, &read);
    /* The directory, which stays open. */
    at = open_expect(VSR_IO_SQE_OPENAT);
    CHECK((h.pending[at].sqe.op_flags & O_DIRECTORY) != 0);
    harness_complete(at);
    CHECK(h.store->state == VSR_IO_STORE_OPENING);
    CHECK(h.store->dir_slot == FILE_SLOT_BASE &&
          disk.dir_slot == (int32_t)FILE_SLOT_BASE);
    /* The probe. */
    at = open_expect(VSR_IO_SQE_OPENAT);
    CHECK(strcmp(h.pending[at].sqe.addr, DIRECTORY "/log") == 0);
    CHECK(h.store->file_slot == FILE_SLOT_BASE + 1);
    harness_complete(at);
    for (uint32_t i = 0; i < 2; ++i) {
        CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
        expect_no_completion();
        harness_complete(open_expect(VSR_IO_SQE_GETDENTS));
    }
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    expect_no_completion();
    /* The create, under the other name. */
    at = open_expect(VSR_IO_SQE_OPENAT);
    CHECK((h.pending[at].sqe.op_flags & (O_CREAT | O_TRUNC)) ==
          (O_CREAT | O_TRUNC));
    harness_complete(at);
    CHECK(h.store->log_slot == (int32_t)FILE_SLOT_BASE + 1);
    CHECK(disk.tmp && !disk.exists);
    /* One FALLOCATE per slot, sequentially. */
    for (uint32_t i = 0; i < c.segments; ++i) {
        at = open_expect(VSR_IO_SQE_FALLOCATE);
        CHECK(h.pending[at].sqe.length ==
              c.segment_bytes + (i == 0 ? 2 * BLOCK : 0));
        harness_complete(at);
    }
    CHECK(disk.size == 2 * BLOCK + c.segments * c.segment_bytes);
    CHECK(h.store->file_size == disk.size);
    /* Both superblocks in one write. */
    at = open_expect(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset == 0 &&
          h.pending[at].sqe.length == 2 * BLOCK);
    harness_complete(at);
    read_superblock(0, &a);
    read_superblock(1, &b);
    CHECK(memcmp(&a, &b, sizeof(a)) == 0);
    CHECK(a.generation != 0 && a.generation == h.store->generation);
    CHECK(a.revision == 1 && a.run == 1 && a.slots == c.segments);
    CHECK(a.start_segment == 1 && a.start_slot == 0 && a.durable_floor == 0);
    CHECK(a.block_bytes == BLOCK && a.segment_bytes == c.segment_bytes);
    CHECK(a.header_blocks == h.header_bytes / BLOCK);
    CHECK(a.cluster_hi == 0 && a.cluster_lo == 0 && a.replica == 0);
    CHECK(h.store->slots == c.segments);
    /* The first segment's header, from the ring. */
    expect_no_completion();
    at = open_expect(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset == 2 * BLOCK &&
          h.pending[at].sqe.length == h.header_bytes);
    CHECK(h.pending[at].sqe.addr == h.store->ring);
    CHECK(h.store->current == 0 &&
          h.store->segments[0].phase == VSR_IO_SEGMENT_HEADER);
    CHECK(h.store->segments[0].number == 1 && h.store->next_segment == 2);
    CHECK(h.store->head == h.header_bytes && h.store->issued == h.header_bytes);
    CHECK(h.store->file_head == 2 * BLOCK + h.header_bytes);
    CHECK(h.store->extents_count == 1 && h.store->extents[0].header == 1);
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    expect_no_completion();
    harness_complete(at);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_OPEN);
    CHECK(h.store->segments[0].header_write == NONE);
    /* The whole file, its size included, then its name. */
    at = open_expect(VSR_IO_SQE_FSYNC);
    CHECK(h.pending[at].sqe.fd == h.store->log_slot &&
          h.pending[at].sqe.op_flags == 0);
    harness_complete(at);
    CHECK(disk.flushes == 1 && disk.size_media == disk.size);
    harness_complete(open_expect(VSR_IO_SQE_RENAMEAT));
    CHECK(disk.exists && !disk.tmp && !disk.exists_media);
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    expect_no_completion();
    at = open_expect(VSR_IO_SQE_FSYNC);
    CHECK(h.pending[at].sqe.fd == disk.dir_slot &&
          h.pending[at].sqe.op_flags == 0);
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    expect_no_completion();
    harness_complete(at);
    CHECK(h.store->state == VSR_IO_STORE_READY);
    CHECK(disk.exists_media && disk.dir_flushes == 1);
    expect_completion(op, VSR_IO_NOT_FOUND);
    expect_no_completion();
    read_header(0, &header);
    CHECK(header.segment == 1 && header.run == 1 && header.flags == 0);
    CHECK(header.generation == a.generation && header.last_sequence == 0);
    CHECK(header.durable_floor == 0 && header.log_begin == 0);
    CHECK(harness_prepare() == 0);
    vsr_io_store_status(h.store, &status);
    CHECK(status.readable == 0 && status.written == 0 && status.durable == 0);
    CHECK(status.unwritten_bytes == 0 && status.live_segments == 1);
    CHECK(status.capacity_bytes == c.segments * c.segment_bytes);
    CHECK(status.used_bytes == h.header_bytes && status.error == 0);
    CHECK(h.store->dir_slot == FILE_SLOT_BASE);
    CHECK(vsr_io_store_close(h.store) == VSR_OK);
    CHECK(h.store->state == VSR_IO_STORE_CLOSED && h.store->log_slot == -1);
    CHECK(h.store->dir_slot == NONE);
    harness_close();
}

static void test_create(void)
{
    create_records(VSR_IO_SYNC_FDATASYNC);
    create_records(VSR_IO_SYNC_DSYNC);
}

static uint64_t open_load(uint32_t mode);
static void store_run(const struct txn *t);
static void expect_recovered(const struct config *c, uint64_t sequence);

/* Every record of a creation, the directory's OPENAT first, fails in turn
 * with an error that is no shortage: the store is FAILED, and so is everything
 * that waits, the RECOVERY load or the STORE of a RECOVER's warm-up. */
static void test_create_failures(void)
{
    static const uint8_t sync_modes[2] = {VSR_IO_SYNC_FDATASYNC,
                                          VSR_IO_SYNC_DSYNC};
    static const uint32_t start_modes[2] = {VSR_START_NEW, VSR_START_RECOVER};

    static const int32_t errors[3] = {-EIO, -EACCES, -EROFS};

    for (uint32_t variant = 0; variant < 12; ++variant) {
        struct config c = base_config();
        int32_t error = errors[variant >> 2];
        uint32_t mode = start_modes[variant & 1];
        uint32_t records = 0;
        bool failed = true;

        c.sync_mode = sync_modes[variant >> 1 & 1];
        for (uint32_t fail = 0; failed; ++fail) {
            uint64_t op;
            uint32_t at;

            harness_open(&c);
            op = open_load(mode);
            failed = false;
            for (uint32_t i = 0; (at = open_next()) != NONE; ++i) {
                if (i == fail) {
                    harness_complete_with(at, error);
                    failed = true;
                    break;
                }
                harness_complete(at);
                if (i == 3 && mode == VSR_START_RECOVER) {
                    expect_completion(op, VSR_IO_NOT_FOUND);
                    op = submit(txn_append(1, 1, 50));
                }
                if (h.store->state != VSR_IO_STORE_READY) {
                    expect_no_completion();
                }
            }
            if (!failed) {
                /* Every record was tried. */
                CHECK(h.store->state == VSR_IO_STORE_READY);
                records = fail;
                harness_close();
                break;
            }
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            CHECK(h.store->error == error);
            CHECK(!vsr_io_store_waiting(h.store) && h.store->waiting == 0);
            expect_completion(op, VSR_IO_FAILED);
            expect_no_completion();
            harness_poll();
            CHECK(harness_prepare() == 0);
            CHECK(vsr_io_store_close(h.store) == VSR_OK);
            harness_close();
        }
        /* Three OPENATs, the FALLOCATEs, two WRITEs, two FSYNCs, the
         * RENAMEAT, and the two GETDENTS of an empty directory. */
        CHECK(records == 10 + c.segments);
    }
}

/* Stores APPENDs from `*sequence` on until the next needs a slot that the log
 * hasn't: returns that one, with `*sequence` after it. */
static const struct txn *fill_log(uint64_t *sequence)
{
    for (;;) {
        const struct txn *t = txn_append((*sequence)++, 4, 128);

        if (h.store->current == h.store->slots - 1 &&
            h.store->segments[h.store->current].used + t->bytes >
                h.store->options.segment_bytes) {
            return t;
        }
        store_run(t);
    }
}

/* Opens what a crash left and checks that nothing of it stops the replica:
 * NOT_FOUND and READY, over the log when its name survived. A SYNC then
 * completed OK outlives another crash that loses all a flush didn't cover. */
static void creation_survived(const struct config *c, uint32_t mode)
{
    const struct vsr_loaded *loaded = NULL;
    uint32_t lease = NONE;
    uint64_t op;

    for (uint32_t i = 0; i < 2; ++i) {
        bool found = disk.exists;

        harness_open_keep(c, true);
        CHECK(harness_recover(mode, &loaded, &lease) == VSR_IO_NOT_FOUND);
        CHECK(h.store->state == VSR_IO_STORE_READY);
        CHECK((disk.fallocates == 0) == found);
        CHECK(disk.exists);
        disk_crash_names(NAMES_LOST); /* Empty, and still whole. */
        CHECK(disk.exists);
    }
    harness_open_keep(c, true);
    CHECK(harness_recover(mode, &loaded, &lease) == VSR_IO_NOT_FOUND);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    op = submit_sync(1);
    harness_run();
    expect_completion(op, VSR_IO_OK);
}

/* A creation stopped after each record issued, its effect applied or not,
 * and each completed, the crash losing what no flush covers: the blocks,
 * the file's size and, in a second round, the names. A directory holds no
 * `log`, or one that recovers. */
static void test_create_crash(void)
{
    static const uint8_t sync_modes[2] = {VSR_IO_SYNC_FDATASYNC,
                                          VSR_IO_SYNC_DSYNC};

    for (uint32_t variant = 0; variant < 8; ++variant) {
        struct config c = base_config();
        bool keep_names = (variant & 1) != 0;
        uint32_t mode = (variant & 2) != 0 ? VSR_START_RECOVER : VSR_START_NEW;
        uint32_t logs = 0;
        bool over = false;

        c.sync_mode = sync_modes[variant >> 2];
        for (uint32_t stop = 0; !over; ++stop) {
            harness_open(&c);
            (void)open_load(mode);
            /* Each record is issued, applied to the disk, completed. */
            for (uint32_t i = 0; i <= stop; i += 3) {
                int32_t result = 0;
                uint32_t at = open_next();

                if (at == NONE) {
                    over = true;
                    break;
                }
                if (i + 1 <= stop) {
                    CHECK(disk_apply(&h.pending[at].sqe, &result));
                }
                if (i + 2 <= stop) {
                    harness_complete_with(at, result);
                }
            }
            CHECK(!over || disk.exists);
            disk_crash_names(keep_names ? NAMES_KEPT : NAMES_LOST);
            logs += disk.exists ? 1 : 0;
            creation_survived(&c, mode);
            harness_close();
        }
        /* The name lives from the rename on, or from the FSYNC after it. */
        CHECK(logs == (keep_names ? 6u : 3u));
    }
}

/* A `log.tmp` an earlier crash left, with no `log`: a missing log under
 * every start mode, whatever the file holds, a whole log included. With a
 * `log` beside it nothing reads it or touches it. */
static void test_create_leftover(void)
{
    const struct vsr_loaded *loaded = NULL;
    struct config c = base_config();
    uint32_t lease = NONE;

    for (uint32_t i = 0; i < 6; ++i) {
        uint32_t mode = i / 2;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
        harness_run();
        disk_crash(false);
        if (i % 2 != 0) {
            memset(disk_image, 0xA5, sizeof(disk_image));
            disk.size = DISK_BYTES;
        }
        memcpy(disk_flushed, disk_image, sizeof(disk_flushed));
        disk.exists = disk.exists_media = false;
        disk.tmp = disk.tmp_media = true;
        harness_open_keep(&c, true);
        CHECK(harness_recover(mode, &loaded, &lease) == VSR_IO_NOT_FOUND);
        CHECK(disk.exists && !disk.tmp);
        CHECK(disk.size == 2 * BLOCK + c.segments * c.segment_bytes);
        CHECK(h.store->readable == 0 && h.store->run == 1);
        disk_crash_names(NAMES_LOST);
        CHECK(disk.exists && !disk.tmp);
        creation_survived(&c, mode);
        harness_close();
    }
    harness_open(&c);
    harness_start(VSR_START_NEW);
    disk.tmp = disk.tmp_media = true;
    disk_crash(false);
    creation_survived(&c, VSR_START_RECOVER);
    CHECK(disk.tmp);
    harness_close();
}

/* Recovery in either sync mode ends with an FSYNC of the directory, after
 * every other record; its failure fences. */
static void test_recover_names(void)
{
    static const uint8_t sync_modes[2] = {VSR_IO_SYNC_FDATASYNC,
                                          VSR_IO_SYNC_DSYNC};

    for (uint32_t variant = 0; variant < 4; ++variant) {
        struct config c = base_config();
        bool fails = (variant & 1) != 0;
        bool last = false;
        uint64_t op;
        uint32_t at;

        c.sync_mode = sync_modes[variant >> 1 & 1];
        harness_open(&c);
        harness_start(VSR_START_NEW);
        disk_crash(false);
        harness_open_keep(&c, true);
        op = open_load(VSR_START_NEW);
        while ((at = open_next()) != NONE) {
            CHECK(!last);
            expect_no_completion();
            last = h.pending[at].sqe.opcode == VSR_IO_SQE_FSYNC &&
                   h.pending[at].sqe.fd == disk.dir_slot;
            if (last && fails) {
                harness_complete_with(at, -EIO);
            } else {
                harness_complete(at);
            }
        }
        CHECK(last);
        CHECK(h.store->state ==
              (fails ? VSR_IO_STORE_FAILED : VSR_IO_STORE_READY));
        CHECK(h.store->error == (fails ? -EIO : 0));
        expect_completion(op, fails ? VSR_IO_FAILED : VSR_IO_NOT_FOUND);
        expect_no_completion();
        CHECK(disk.dir_flushes == (fails ? 0u : 1u));
        harness_close();
    }
}

/* The process that created the log died between the rename and the
 * directory's FSYNC: the next open finds a name only the page cache holds,
 * and no SYNC it acknowledges goes with it at a machine's crash. */
static void test_recover_unsynced_name(void)
{
    const struct vsr_loaded *loaded = NULL;
    struct config c = base_config();
    uint32_t lease = NONE;
    uint64_t op;

    harness_open(&c);
    (void)open_load(VSR_START_NEW);
    while (!disk.exists) {
        harness_complete(open_next());
    }
    CHECK(!disk.exists_media);
    disk_process_crash();
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_NEW, &loaded, &lease) == VSR_IO_NOT_FOUND);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    op = submit_sync(1);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    disk_crash_names(NAMES_LOST);
    CHECK(disk.exists);
    expect_recovered(&c, 1);
    harness_close();
}

/* Fills the engine's file slots but `left` of the stores' part: every slot
 * the others may take, then the stores' (docs/design/io/engine.md, "Engine
 * file slots"). Returns the last slot taken. */
static uint32_t fill_slots(uint32_t left)
{
    uint32_t stores = 2 * h.io->options.limits.replicas;
    uint32_t slot = NONE;

    while (vsr_io_engine_slot_alloc(h.io) != NONE) {
    }
    for (uint32_t i = left; i < stores; ++i) {
        slot = vsr_io_engine_store_slot_alloc(h.io);
        CHECK(slot != NONE);
    }
    return slot;
}

/* The store opens two files at a time, the directory and the log under
 * either name: the two slots an engine keeps for each replica are enough,
 * with every other slot taken. */
static void test_create_two_slots(void)
{
    struct config c = base_config();

    harness_open(&c);
    for (uint32_t open = 0; open < 2; ++open) { /* Created, recovered. */
        (void)fill_slots(2);
        harness_start(VSR_START_NEW);
        CHECK(vsr_io_engine_store_slot_alloc(h.io) == NONE);
        CHECK(vsr_io_engine_slot_alloc(h.io) == NONE);
        disk_crash(false);
        harness_open_keep(&c, true);
    }
    harness_close();
}

/* No slot for the directory, or none left for the log (the stores' part
 * taken, as while a detached replica's are still being cleared): the open
 * waits, says ENFILE, and goes on once the engine has one. */
static void test_open_no_slot(void)
{
    struct config c = base_config();

    for (uint32_t left = 0; left < 2; ++left) {
        struct vsr_io_store_status status;
        uint32_t slot = NONE;
        uint64_t op;

        harness_open(&c);
        slot = fill_slots(left);
        op = open_load(VSR_START_NEW);
        if (left == 1) {
            harness_complete(open_expect(VSR_IO_SQE_OPENAT));
        }
        harness_poll();
        CHECK(harness_prepare() == 0);
        /* Found in a prepare: the loop polls again at once. */
        CHECK(h.io->deadlines.entries[DEADLINE_FLUSH].when <= h.now);
        for (uint32_t i = 0; i < 12; ++i) {
            vsr_io_store_status(h.store, &status);
            CHECK(status.waiting == ENFILE && status.error == 0);
            harness_poll();
            CHECK(vsr_io_store_deadline(h.store) > h.now);
            CHECK(h.io->deadlines.entries[DEADLINE_FLUSH].when ==
                  vsr_io_store_deadline(h.store));
            h.now = vsr_io_store_deadline(h.store);
            harness_poll();
            CHECK(harness_prepare() == 0);
        }
        expect_no_completion();
        vsr_io_engine_slot_free(h.io, slot);
        if (left == 0) {
            vsr_io_engine_slot_free(h.io, slot - 1); /* The log's. */
        }
        harness_run();
        CHECK(h.store->state == VSR_IO_STORE_READY);
        vsr_io_store_status(h.store, &status);
        CHECK(status.waiting == 0 && status.error == 0);
        expect_completion(op, VSR_IO_NOT_FOUND);
        harness_close();
    }
}

/* RECOVER of a missing log: NOT_FOUND once the directory is listed, the log
 * created behind it, and a STORE issued meanwhile held until the store is
 * READY. */
static void test_recover_missing(void)
{
    struct config c = base_config();
    struct vsr_store_read read;
    uint64_t op;
    uint64_t store_op;
    uint32_t at;

    harness_open(&c);
    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    op = next_op();
    vsr_io_store_open(h.store, VSR_START_RECOVER, &h.identity, op, &read);
    harness_complete(open_expect(VSR_IO_SQE_OPENAT)); /* The directory. */
    expect_no_completion();
    harness_complete(open_expect(VSR_IO_SQE_OPENAT));
    for (uint32_t i = 0; i < 2; ++i) {
        expect_no_completion();
        harness_complete(open_expect(VSR_IO_SQE_GETDENTS));
    }
    expect_completion(op, VSR_IO_NOT_FOUND);
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    CHECK(h.store->damaged == VSR_IO_STORE_NOT_DAMAGED);
    store_op = submit(txn_append(1, 1, 16));
    expect_no_completion();
    /* Everything up to the header write. */
    for (;;) {
        CHECK(harness_prepare() == 1);
        at = pending_first();
        if (h.pending[at].sqe.opcode == VSR_IO_SQE_WRITE &&
            h.pending[at].sqe.offset == 2 * BLOCK) {
            break;
        }
        harness_complete(at);
        expect_no_completion();
    }
    CHECK(h.store->stores_count == 1);
    harness_complete(at);
    /* The file's flush, its name, the directory's flush, then READY. */
    harness_complete(open_expect(VSR_IO_SQE_FSYNC));
    harness_complete(open_expect(VSR_IO_SQE_RENAMEAT));
    expect_no_completion();
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    harness_complete(open_expect(VSR_IO_SQE_FSYNC));
    CHECK(h.store->state == VSR_IO_STORE_READY);
    expect_completion(store_op, VSR_IO_OK);
    expect_no_completion();
    CHECK(h.store->readable == 1 && h.store->stores_count == 0);
    harness_close();
}

/* An existing log routes to recovery under every start mode; a file without
 * a valid superblock is CORRUPT, which fences. */
static void test_open_existing(void)
{
    struct config c = base_config();
    struct vsr_store_read read;
    uint64_t op;

    harness_open(&c);
    disk.exists = true;
    disk.size = 2 * BLOCK;
    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    op = next_op();
    vsr_io_store_open(h.store, VSR_START_NEW, &h.identity, op, &read);
    harness_complete(open_expect(VSR_IO_SQE_OPENAT)); /* The directory. */
    harness_complete(open_expect(VSR_IO_SQE_OPENAT));
    CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
    CHECK(h.store->log_slot == (int32_t)FILE_SLOT_BASE + 1);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_STATX));
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    CHECK(h.store->state == VSR_IO_STORE_FAILED);
    expect_completion(op, VSR_IO_CORRUPT);
    expect_no_completion();
    /* Every later op fails at once. */
    CHECK(vsr_io_store_store(h.store, 77, &txn_append(1, 1, 8)->store) ==
          VSR_OK);
    expect_completion(77, VSR_IO_FAILED);
    CHECK(vsr_io_store_sync(h.store, 78, 1) == VSR_OK);
    expect_completion(78, VSR_IO_FAILED);
    CHECK(harness_prepare() == 0);
    harness_close();
}

/* A STORE completes when packed; the write covers its block, padded; the
 * disk mirrors the ring; the next record goes to the next block. */
static void test_store_packs(void)
{
    struct config c = base_config();
    struct vsr_io_store_status status;
    const struct txn *t1;
    const struct txn *t2;
    uint64_t op;
    uint64_t data;
    uint32_t at;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    data = 2 * BLOCK + h.header_bytes;
    t1 = txn_append(1, 2, 40);
    op = submit(t1);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->readable == 1 && h.store->written == 0);
    check_ring_record(1, 0);
    CHECK(h.store->head == h.header_bytes + t1->bytes);
    CHECK(h.store->file_head == data + t1->bytes);
    vsr_io_store_status(h.store, &status);
    CHECK(status.unwritten_bytes == t1->bytes);
    /* Malformed STOREs are the caller's bug. */
    CHECK(vsr_io_store_store(h.store, 0, &t1->store) == VSR_EINVAL);
    CHECK(vsr_io_store_store(h.store, 99, NULL) == VSR_EINVAL);
    CHECK(vsr_io_store_store(h.store, 99, &t1->store) == VSR_EINVAL);
    CHECK(vsr_io_store_store(h.store, 99, &txn_append(3, 1, 8)->store) ==
          VSR_EINVAL);
    expect_no_completion();
    /* The write: one padded block, straight from the ring. */
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE);
    CHECK(h.pending[at].sqe.offset == data);
    CHECK(h.pending[at].sqe.length == round_up(t1->bytes, BLOCK));
    CHECK(h.pending[at].sqe.addr == h.store->ring + h.header_bytes);
    CHECK(h.store->issued == round_up(h.header_bytes + t1->bytes, BLOCK));
    CHECK(h.store->head == h.store->issued); /* Padded. */
    CHECK(h.store->writes_count == 1);
    CHECK(harness_prepare() == 0); /* One record write per prepare. */
    /* A record packed meanwhile goes after the pad. */
    t2 = txn_append(2, 1, 100);
    op = submit(t2);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->head == h.store->issued + t2->bytes);
    CHECK(h.store->written == 0);
    harness_complete(at);
    CHECK(h.store->written == 1 && h.store->writes_count == 0);
    CHECK(memcmp(disk_image + data, h.store->ring + h.header_bytes,
                 round_up(t1->bytes, BLOCK)) == 0);
    CHECK(scan_records(data, data + round_up(t1->bytes, BLOCK), 1) == 1);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset == data + round_up(t1->bytes, BLOCK));
    harness_complete(at);
    CHECK(h.store->written == 2);
    CHECK(scan_records(data, h.store->file_head, 1) == 2);
    CHECK(disk.writes == 4); /* Superblocks, header, two records. */
    vsr_io_store_status(h.store, &status);
    CHECK(status.readable == 2 && status.written == 2 && status.durable == 0);
    CHECK(status.unwritten_bytes == 0);
    harness_close();
}

/* Backpressure: STOREs are held once the unwritten bytes exceed
 * write_behind_bytes and proceed as writes complete, in order. */
static void test_write_behind(void)
{
    struct config c = base_config();
    uint64_t ops[16] = {0};
    uint64_t sequence = 1;
    uint32_t at;

    c.write_behind_bytes = 2 * BLOCK;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    /* Pack without writing until a STORE is held. */
    while (h.store->stores_count == 0) {
        const struct txn *t = txn_append(sequence, 4, 100);

        CHECK(t->bytes > BLOCK && t->bytes < 2 * BLOCK);
        ops[sequence] = submit(t);
        if (h.store->stores_count == 0) {
            expect_completion(ops[sequence], VSR_IO_OK);
        }
        sequence++;
        CHECK(sequence < 8);
    }
    expect_no_completion();
    CHECK(h.store->head - h.header_bytes > c.write_behind_bytes);
    /* More STOREs queue behind it, in order. */
    ops[sequence] = submit(txn_trim(sequence, 1));
    sequence++;
    CHECK(h.store->stores_count == 2);
    expect_no_completion();
    /* SYNC of a held sequence is accepted; beyond the newest is a bug. */
    CHECK(vsr_io_store_sync(h.store, 500, sequence) == VSR_EINVAL);
    CHECK(vsr_io_store_sync(h.store, 501, 0) == VSR_EINVAL);
    /* The write of everything packed lets the held STOREs proceed once it
     * completes and poll runs; not before. */
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    harness_poll();
    expect_no_completion();
    CHECK(h.store->stores_count == 2);
    harness_complete(at);
    CHECK(h.store->stores_count == 0);
    expect_completion(ops[sequence - 2], VSR_IO_OK);
    expect_completion(ops[sequence - 1], VSR_IO_OK);
    expect_no_completion();
    CHECK(h.store->readable == sequence - 1);
    harness_run();
    CHECK(h.store->written == sequence - 1);
    CHECK(scan_records(2 * BLOCK + h.header_bytes, h.store->file_head, 1) ==
          sequence - 1);
    harness_close();
}

/* SYNC in FDATASYNC mode: the flush waits for every earlier write, writes
 * completing out of order do not advance `written`, and the SYNC
 * completes only after the flush. */
static void test_sync_fdatasync(void)
{
    struct config c = base_config();
    uint64_t sync_op;
    uint64_t early;
    uint32_t first;
    uint32_t second;
    uint32_t flush;

    c.write_behind_bytes = 8 * BLOCK;
    c.cache_bytes += 4 * BLOCK;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    first = pending_of(VSR_IO_SQE_WRITE);
    expect_completion(submit(txn_append(2, 1, 60)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    second = pending_last_of(VSR_IO_SQE_WRITE);
    CHECK(second != first && h.store->writes_count == 2);
    CHECK(harness_prepare() == 0); /* inflight_writes reached. */
    sync_op = submit_sync(2);
    expect_no_completion();
    CHECK(h.store->flush_target == 2);
    harness_poll();
    CHECK(h.store->flush_pending == 1);
    CHECK(harness_prepare() == 0); /* Nothing written yet. */
    /* The second write completes first: nothing advances. */
    harness_complete(second);
    CHECK(h.store->written == 0 && h.store->writes_count == 2);
    CHECK(harness_prepare() == 0);
    expect_no_completion();
    harness_complete(first);
    CHECK(h.store->written == 2 && h.store->writes_count == 0);
    expect_no_completion();
    /* Now the flush, then the SYNC. */
    CHECK(harness_prepare() == 1);
    flush = pending_of(VSR_IO_SQE_FSYNC);
    CHECK(flush != NONE && h.store->flush_slot != NONE);
    CHECK(harness_prepare() == 0);
    /* A SYNC arriving while the flush is out waits for the next one. */
    early = submit_sync(1);
    expect_no_completion();
    harness_complete(flush);
    CHECK(h.store->flushed == 2 && h.store->durable == 2);
    expect_completion(sync_op, VSR_IO_OK);
    expect_completion(early, VSR_IO_OK);
    expect_no_completion();
    CHECK(disk.flushes == 1);
    harness_poll();
    CHECK(harness_prepare() == 0); /* Nothing to flush again. */
    /* A SYNC of a durable sequence completes at once. */
    expect_completion(submit_sync(2), VSR_IO_OK);
    expect_completion(submit_sync(1), VSR_IO_OK);
    /* The next record carries the acknowledged floor. */
    expect_completion(submit(txn_append(3, 1, 8)), VSR_IO_OK);
    check_ring_record(3, 2);
    harness_run();
    CHECK(disk.flushes == 1 && h.store->written == 3);
    harness_close();
}

/* DSYNC mode: no flush record; SYNC completes when written reaches it. */
static void test_sync_dsync(void)
{
    struct config c = base_config();
    uint64_t sync_op;
    uint32_t at;

    c.sync_mode = VSR_IO_SYNC_DSYNC;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    CHECK((disk.flags & O_DSYNC) != 0);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    sync_op = submit_sync(1);
    expect_no_completion();
    harness_poll();
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE);
    harness_complete(at);
    expect_completion(sync_op, VSR_IO_OK);
    CHECK(h.store->durable == 1 && h.store->written == 1);
    harness_poll();
    CHECK(harness_prepare() == 0);
    CHECK(disk.flushes == 0);
    harness_close();
}

/* sync_delay_ns holds the flush on the SYNC deadline handle. */
static void test_sync_delay(void)
{
    struct config c = base_config();
    uint64_t sync_op;

    c.sync_delay_ns = 5000;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    harness_run();
    CHECK(h.store->written == 1);
    sync_op = submit_sync(1);
    CHECK(h.store->flush_pending == 2);
    harness_poll();
    CHECK(h.store->flush_pending == 0);
    CHECK(h.store->flush_deadline == h.now + 5000);
    CHECK(vsr_io_store_deadline(h.store) == h.now + 5000);
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) == h.now + 5000);
    CHECK(harness_prepare() == 0);
    h.now += 4999;
    harness_poll();
    CHECK(harness_prepare() == 0);
    /* A second SYNC joins the batch. */
    CHECK(vsr_io_store_sync(h.store, 900, 1) == VSR_OK);
    CHECK(h.store->flush_deadline == h.now + 1);
    h.now += 1;
    harness_poll();
    CHECK(h.store->flush_deadline == VSR_NO_DEADLINE);
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) == VSR_NO_DEADLINE);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_FSYNC));
    expect_completion(sync_op, VSR_IO_OK);
    expect_completion(900, VSR_IO_OK);
    CHECK(disk.flushes == 1);
    harness_close();
}

/* Segments: a record that does not fit seals the segment (its last block
 * padded), the next slot's header is packed at a block boundary and
 * written on its own, and the records after it wait for that write. */
static void test_segments(void)
{
    struct config c = base_config();
    struct vsr_io_wire_segment header;
    uint64_t sequence = 1;
    uint64_t sealed_at;
    uint32_t at;
    uint32_t record_write;

    c.segments = c.max_segments = 3;
    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes += 4 * c.segment_bytes; /* Less than half unflushed. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    /* Fill slot 0 up to its seal. */
    while (h.store->current == 0) {
        expect_completion(submit(txn_append(sequence, 4, 128)), VSR_IO_OK);
        sequence++;
        CHECK(sequence < 64);
    }
    sealed_at = sequence - 2;
    CHECK(h.store->current == 1 && h.store->readable == sequence - 1);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    CHECK(h.store->segments[0].last_sequence == sealed_at);
    CHECK(h.store->segments[0].used <= c.segment_bytes);
    CHECK(h.store->segments[0].used % BLOCK == 0); /* Padded. */
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_HEADER);
    CHECK(h.store->segments[1].number == 2);
    CHECK(h.store->segments[1].first_sequence == sequence - 1);
    CHECK(h.store->extents_count == 2);
    CHECK(h.store->extents[1].header == 1 && h.store->extents[1].segment == 1);
    CHECK(h.store->extents[1].file_offset == slot_offset(1));
    CHECK(h.store->extents[1].ring_offset % BLOCK == 0);
    /* Writes in order: the sealed segment's records, then the header,
     * then the new segment's records only after the header completed. */
    harness_run();
    CHECK(h.store->written == sequence - 1);
    read_header(1, &header);
    CHECK(header.segment == 2 && header.last_sequence == sealed_at);
    CHECK(header.run == 1 && header.flags == 0);
    CHECK(scan_records(slot_offset(0) + h.header_bytes, slot_offset(1), 1) ==
          sealed_at);
    CHECK(scan_records(slot_offset(1) + h.header_bytes, h.store->file_head,
                       sealed_at + 1) == sequence - 1);
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_OPEN);
    /* The ordering rule, observed step by step on the next seal. */
    while (h.store->current == 1) {
        expect_completion(submit(txn_append(sequence, 4, 128)), VSR_IO_OK);
        sequence++;
        CHECK(sequence < 128);
    }
    CHECK(h.store->current == 2);
    /* The sealed segment's records first (in two writes when the ring
     * wrapped inside it), then the header. */
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    while (h.pending[at].sqe.offset < slot_offset(2)) {
        harness_complete(at);
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_WRITE);
    }
    CHECK(h.pending[at].sqe.offset == slot_offset(2));
    CHECK(h.pending[at].sqe.length == h.header_bytes);
    CHECK(h.store->segments[2].header_write != NONE);
    CHECK(harness_prepare() == 0); /* Records wait for the header. */
    expect_completion(submit(txn_append(sequence, 1, 8)), VSR_IO_OK);
    sequence++;
    CHECK(harness_prepare() == 0);
    harness_complete(at);
    CHECK(h.store->segments[2].phase == VSR_IO_SEGMENT_OPEN);
    CHECK(harness_prepare() == 1);
    record_write = pending_of(VSR_IO_SQE_WRITE);
    CHECK(h.pending[record_write].sqe.offset ==
          slot_offset(2) + h.header_bytes);
    harness_complete(record_write);
    harness_run();
    CHECK(h.store->written == sequence - 1);
    harness_close();
}

/* Growth: the third segment needs a FALLOCATE and a superblock naming the
 * new slot before its header; the STORE waits; a fourth cannot be had. */
static void test_growth(void)
{
    struct config c = base_config();
    struct vsr_io_wire_superblock superblock;
    uint64_t sequence = 1;
    uint64_t held;
    uint32_t at;

    c.segments = 2;
    c.max_segments = 3;
    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes += c.segment_bytes;
    harness_open(&c);
    hold_growth(&c);
    harness_start(VSR_START_NEW);
    held = fill_log(&sequence)->store.sequence;
    allow_growth(&c);
    held = submit(&txns[held]);
    CHECK(h.store->growth != 0 && h.store->current == 1);
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_OPEN);
    expect_no_completion();
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_FALLOCATE);
    CHECK(at != NONE && h.pending[at].sqe.offset == slot_offset(2));
    CHECK(h.pending[at].sqe.length == c.segment_bytes);
    CHECK(harness_prepare() == 0);
    harness_poll();
    expect_no_completion();
    harness_complete(at);
    CHECK(h.store->slots == 2); /* Named by the superblock first. */
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset == 0 &&
          h.pending[at].sqe.length == BLOCK);
    harness_poll();
    expect_no_completion();
    harness_complete(at);
    CHECK(h.store->slots == 3);
    read_superblock(0, &superblock);
    CHECK(superblock.revision == 2 && superblock.slots == 3);
    CHECK(superblock.start_segment == 1 && superblock.start_slot == 0);
    read_superblock(1, &superblock);
    CHECK(superblock.revision == 1);
    harness_poll();
    expect_completion(held, VSR_IO_OK);
    CHECK(h.store->current == 2 && h.store->segments[2].number == 3);
    harness_run();
    CHECK(disk.size == 2 * BLOCK + 3 * c.segment_bytes);
    CHECK(h.store->written == sequence - 1);
    /* No fourth slot, and no RECLAIM ever: every floor keeps every slot, so
     * the STORE that needs one fails with FAILED and the store fences
     * (docs/design/io/store.md, "The tail ring"). */
    while (h.store->state == VSR_IO_STORE_READY) {
        uint64_t op = submit(txn_append(sequence, 4, 128));

        if (h.store->state == VSR_IO_STORE_READY) {
            expect_completion(op, VSR_IO_OK);
            harness_run();
        } else {
            expect_completion(op, VSR_IO_FAILED);
        }
        sequence++;
        CHECK(sequence < 128);
    }
    CHECK(h.store->growth == 0 && h.store->stores_count == 0);
    expect_no_completion();
    harness_close();
}

/* The wrap: records never straddle the ring end, the skipped bytes are
 * not mirrored, the file stays contiguous, and hot() answers only for
 * bytes still in the ring. */
static void test_wrap(void)
{
    struct config c = base_config();
    struct vsr_io_piece piece;
    uint64_t sequence = 1;
    uint64_t first_offset;
    uint64_t first_bytes;
    uint64_t header_bytes;
    uint64_t max_record;
    uint32_t wraps = 0;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 64 * max_record, BLOCK);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    first_offset = h.store->file_head;
    first_bytes = txn_append(1, 3, 100)->bytes;
    expect_completion(submit(&txns[1]), VSR_IO_OK);
    CHECK(
        vsr_io_store_hot(h.store, first_offset, (uint32_t)first_bytes, &piece));
    CHECK(piece.base == h.store->ring + h.header_bytes &&
          piece.length == first_bytes);
    CHECK(!vsr_io_store_hot(h.store, first_offset + 8, (uint32_t)first_bytes,
                            &piece));
    sequence = 2;
    while (wraps < 3) {
        uint64_t before = h.store->head;
        uint64_t file_before = h.store->file_head;
        const struct txn *t = txn_append(sequence, 1 + (uint32_t)(sequence % 4),
                                         (size_t)(sequence * 37 % 200));

        expect_completion(submit(t), VSR_IO_OK);
        if (h.store->head / c.cache_bytes != before / c.cache_bytes) {
            /* A wrap: the record starts at the ring start, the file
             * continued at the next block. */
            wraps++;
            CHECK((h.store->head - t->bytes) % c.cache_bytes == 0);
            CHECK(h.store->file_head - t->bytes ==
                  round_up(file_before, BLOCK));
            CHECK(h.store->file_head - t->bytes ==
                  newest_extent()->file_offset);
        } else {
            CHECK(h.store->file_head == file_before + t->bytes);
        }
        sequence++;
        harness_run();
        CHECK(h.store->written == sequence - 1);
        CHECK(h.store->extents_count <= h.store->extents_capacity);
    }
    CHECK(h.store->head > 3 * c.cache_bytes && h.store->current == 0);
    CHECK(!vsr_io_store_hot(h.store, first_offset, (uint32_t)first_bytes,
                            &piece));
    CHECK(h.store->retained_floor == h.store->head - c.cache_bytes);
    CHECK(vsr_io_store_hot(h.store,
                           h.store->file_head - txns[sequence - 1].bytes,
                           (uint32_t)txns[sequence - 1].bytes, &piece));
    CHECK(scan_records(first_offset, h.store->file_head, 1) == sequence - 1);
    harness_close();
}

/* A hot LOAD's result is a copy in a slab (decisions/hot-load-copies): a
 * lease that is never released holds no STORE. The core's log cache keeps
 * such a lease until later entries overwrite it, and those entries need the
 * STOREs. STOREs pack more than twice the ring over a lease's records, every
 * write completing, and every one completes; the copy still holds the
 * entries at the end. */
static void test_hot_lease_holds_no_store(void)
{
    struct config c = base_config();
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    struct vsr_io_piece piece;
    uint64_t sequence = 2;
    uint64_t first_offset;
    uint64_t header_bytes;
    uint64_t max_record;
    uint32_t lease = NONE;
    uint64_t op;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 64 * max_record, BLOCK);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    first_offset = 2 * BLOCK + h.header_bytes;
    expect_completion(submit(txn_append(1, 4, 200)), VSR_IO_OK);
    harness_run();
    CHECK(vsr_io_store_hot(h.store, first_offset, (uint32_t)txns[1].bytes,
                           &piece));
    op = load_log(1, 1, 5, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 5);
    /* The lease is never released. */
    while (h.store->head <= 2 * c.cache_bytes) {
        op = submit(txn_append(sequence, 4, 200));
        harness_run();
        if (h.store->stores_count != 0) {
            fprintf(stderr, "STORE %" PRIu64 " held: head %" PRIu64 "\n",
                    sequence, h.store->head);
        }
        CHECK(h.store->stores_count == 0 && h.store->writes_count == 0);
        expect_completion(op, VSR_IO_OK);
        sequence++;
        CHECK(sequence < TXN_MAX);
    }
    /* The ring overwrote the record; the result did not change. */
    CHECK(!vsr_io_store_hot(h.store, first_offset, (uint32_t)txns[1].bytes,
                            &piece));
    entries = loaded->items;
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&entries[i], &txns[1], i);
    }
    release_lease(lease);
    harness_close();
}

/* The idle superblock write (decisions/durable-floor): after a SYNC with no
 * record packed within the flush interval, the floor goes to the superblock; a
 * record packed meanwhile skips it. */
static void test_idle_superblock(void)
{
    struct config c = base_config();
    struct vsr_io_wire_superblock superblock;
    uint64_t sync_op;
    uint32_t at;

    c.flush_interval_ns = 0; /* 100 ms. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    expect_completion(submit(txn_append(2, 1, 50)), VSR_IO_OK);
    sync_op = submit_sync(2);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    CHECK(h.store->durable == 2 && h.store->superblock_floor == 0);
    CHECK(h.store->idle_deadline == h.now + UINT64_C(100000000));
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) ==
          h.store->idle_deadline);
    h.now += UINT64_C(99999999);
    harness_poll();
    CHECK(harness_prepare() == 0);
    /* A record packed meanwhile: the write is skipped. */
    expect_completion(submit(txn_append(3, 1, 50)), VSR_IO_OK);
    check_ring_record(3, 2);
    h.now += 1;
    harness_poll();
    CHECK(h.store->idle_deadline == VSR_NO_DEADLINE);
    CHECK(h.store->superblock_dirty == 0);
    harness_run();
    CHECK(h.store->superblock_floor == 0 && h.store->superblock_revision == 1);
    /* The next SYNC re-arms it; quiet this time. */
    sync_op = submit_sync(3);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    CHECK(h.store->durable == 3);
    CHECK(h.store->idle_deadline == h.now + UINT64_C(100000000));
    h.now += UINT64_C(100000000);
    harness_poll();
    CHECK(h.store->superblock_dirty == 1);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset == 0);
    harness_complete(at);
    CHECK(h.store->superblock_floor == 3 && h.store->superblock_revision == 2);
    read_superblock(0, &superblock);
    CHECK(superblock.durable_floor == 3 && superblock.revision == 2);
    harness_poll();
    CHECK(h.store->idle_deadline == VSR_NO_DEADLINE);
    CHECK(harness_prepare() == 1); /* The flush that puts it on media. */
    harness_complete(pending_of(VSR_IO_SQE_FSYNC));
    harness_poll();
    CHECK(harness_prepare() == 0);
    /* Alternating copies: the next rewrite goes to copy B. */
    sync_op = submit_sync(3);
    expect_completion(sync_op, VSR_IO_OK);
    expect_completion(submit(txn_append(4, 1, 50)), VSR_IO_OK);
    sync_op = submit_sync(4);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    h.now += UINT64_C(100000000);
    harness_run();
    read_superblock(1, &superblock);
    CHECK(superblock.durable_floor == 4 && superblock.revision == 3);
    harness_close();
}

#define INTERVAL UINT64_C(7000)

static struct config replicated_config(uint8_t sync_mode)
{
    struct config c = plain_config();

    c.durability = VSR_REPLICATED;
    c.identity.durability = VSR_REPLICATED;
    c.sync_mode = sync_mode;
    c.flush_interval_ns = INTERVAL;
    return c;
}

static uint64_t status_durable(void)
{
    struct vsr_io_store_status status;

    vsr_io_store_status(h.store, &status);
    return status.durable;
}

/* Polls a quiet store across many intervals: no record is issued and no
 * deadline is left. */
static void expect_quiet(void)
{
    CHECK(h.pending_count == 0);
    for (uint32_t i = 0; i < 20; ++i) {
        h.now += INTERVAL / 2;
        harness_poll();
        CHECK(harness_prepare() == 0);
    }
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) == VSR_NO_DEADLINE);
}

/* The idle write is due: one superblock write carries `floor`, and one flush
 * follows it unless the log is O_DSYNC. */
static void expect_idle_write(uint64_t floor)
{
    struct vsr_io_wire_superblock superblock;
    uint32_t copy = h.store->superblock_next;
    uint32_t at;

    harness_poll();
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset == copy * BLOCK);
    harness_complete(at);
    read_superblock(copy, &superblock);
    CHECK(superblock.durable_floor == floor);
    harness_poll();
    if (h.options.sync_mode == VSR_IO_SYNC_FDATASYNC) {
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_FSYNC);
        CHECK(at != NONE);
        harness_complete(at);
    }
    harness_poll();
    CHECK(harness_prepare() == 0);
}

/* Replicated mode has no SYNC: `durable` is the sequence on media. FDATASYNC:
 * the log is flushed on the interval, and the flush raises it. DSYNC: the
 * write does, and nothing is flushed. Either way the next record carries it,
 * and a store with none to pack writes it to the superblock once. */
static void test_replicated_flush(void)
{
    static const uint8_t modes[2] = {VSR_IO_SYNC_FDATASYNC, VSR_IO_SYNC_DSYNC};

    for (uint32_t m = 0; m < 2; ++m) {
        const bool dsync = modes[m] == VSR_IO_SYNC_DSYNC;
        struct config c = replicated_config(modes[m]);
        uint32_t writes;

        /* A record packed behind it carries it: no idle write. */
        for (uint32_t quiet = 0; quiet < 2; ++quiet) {
            harness_open(&c);
            harness_start(VSR_START_NEW);
            expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
            CHECK(harness_prepare() == 1);
            harness_poll();
            CHECK(status_durable() == 0);
            harness_run();
            CHECK(h.store->written == 1);
            CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) ==
                  h.now + INTERVAL);
            if (!dsync) {
                CHECK(h.store->flushed == 0 && status_durable() == 0);
                h.now += INTERVAL - 1;
                harness_run();
                CHECK(disk.flushes == 0);
                h.now += 1;
                harness_run();
                CHECK(disk.flushes == 1 && h.store->flushed == 1);
                CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) ==
                      h.now + INTERVAL);
            }
            CHECK(status_durable() == 1 && h.store->superblock_floor == 0);
            h.now += INTERVAL - 1;
            harness_poll();
            CHECK(harness_prepare() == 0);
            if (quiet == 0) {
                writes = disk.writes;
                expect_completion(submit(txn_append(2, 1, 50)), VSR_IO_OK);
                check_ring_record(2, 1);
                h.now += 1;
                harness_run();
                CHECK(disk.writes == writes + 1); /* The record alone. */
                CHECK(h.store->superblock_floor == 0);
                harness_close();
                continue;
            }
            h.now += 1;
            writes = disk.writes;
            expect_idle_write(1);
            CHECK(disk.writes == writes + 1);
            CHECK(disk.flushes == (dsync ? 0u : 2u));
            CHECK(status_durable() == 1);
            expect_quiet();
            harness_close();
        }
    }
}

/* Replicated FDATASYNC mode: the write-behind flush and the idle write share
 * the replica's FLUSH deadline handle, which has the earlier of the two,
 * whichever it is, and a poll at each does its work. */
static void test_replicated_deadlines(void)
{
    struct config c = replicated_config(VSR_IO_SYNC_FDATASYNC);
    uint64_t start;
    uint32_t flush;
    uint32_t write;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    harness_run();
    h.now += INTERVAL;
    harness_poll();
    CHECK(harness_prepare() == 1);
    flush = pending_of(VSR_IO_SQE_FSYNC);
    CHECK(flush != NONE);
    /* Record 2 is packed before the flush raises the floor, which the idle
     * write then has to carry, and is written after it. */
    expect_completion(submit(txn_append(2, 1, 50)), VSR_IO_OK);
    check_ring_record(2, 0);
    CHECK(harness_prepare() == 1);
    write = pending_of(VSR_IO_SQE_WRITE);
    harness_complete(flush);
    CHECK(status_durable() == 1);
    start = h.now;
    harness_poll();
    h.now = start + 1000;
    harness_complete(write);
    harness_poll();
    CHECK(h.store->idle_deadline == start + INTERVAL);
    CHECK(h.store->flush_deadline == start + 1000 + INTERVAL);
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) == start + INTERVAL);
    /* The idle write is the earlier one. */
    h.now = start + INTERVAL;
    harness_poll();
    CHECK(harness_prepare() == 1);
    write = pending_of(VSR_IO_SQE_WRITE);
    CHECK(write != NONE && h.pending[write].sqe.offset < 2 * BLOCK);
    harness_complete(write);
    CHECK(h.store->superblock_floor == 1);
    harness_poll();
    CHECK(harness_prepare() == 1);
    flush = pending_of(VSR_IO_SQE_FSYNC);
    CHECK(flush != NONE);
    expect_completion(submit(txn_append(3, 1, 50)), VSR_IO_OK);
    check_ring_record(3, 1);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    harness_complete(flush); /* Covers record 2, not record 3. */
    CHECK(status_durable() == 2 && h.store->written == 3);
    harness_poll();
    /* Now the write-behind flush is. */
    CHECK(h.store->idle_deadline == start + 2 * INTERVAL);
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) ==
          start + 1000 + INTERVAL);
    h.now = start + 1000 + INTERVAL;
    harness_poll();
    CHECK(harness_prepare() == 1);
    flush = pending_of(VSR_IO_SQE_FSYNC);
    CHECK(flush != NONE);
    harness_complete(flush);
    CHECK(status_durable() == 3);
    harness_poll();
    CHECK(harness_prepare() == 0);
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) == start + 2 * INTERVAL);
    h.now = start + 2 * INTERVAL;
    expect_idle_write(3);
    expect_quiet();
    harness_close();
}

/* An error that no wait ends, of a write or a flush, fences: queued ops and
 * later ones complete FAILED, each once. */
static void test_write_error(void)
{
    static const int32_t errors[] = {-EBADF, -EINVAL, -EROFS};

    for (uint32_t variant = 0; variant < 3 * ARRAY_COUNT(errors); ++variant) {
        int32_t error = errors[variant % ARRAY_COUNT(errors)];
        uint32_t kind = variant / ARRAY_COUNT(errors);
        struct config c = base_config();
        struct vsr_io_store_status status;
        uint64_t sync_op;
        uint64_t held = 0;
        uint64_t sequence = 1;

        c.sync_mode = kind == 1 ? VSR_IO_SYNC_DSYNC : VSR_IO_SYNC_FDATASYNC;
        c.write_behind_bytes = 2 * BLOCK;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        if (kind == 2) {
            store_run(txn_append(sequence++, 1, 50));
        }
        while (h.store->stores_count == 0) {
            uint64_t op = submit(txn_append(sequence, 4, 200));

            if (h.store->stores_count == 0) {
                expect_completion(op, VSR_IO_OK);
            } else {
                held = op;
            }
            sequence++;
        }
        sync_op = submit_sync(1);
        harness_poll();
        CHECK(harness_prepare() == (kind == 2 ? 2 : 1));
        harness_complete_with(
            pending_of(kind == 2 ? VSR_IO_SQE_FSYNC : VSR_IO_SQE_WRITE), error);
        CHECK(h.store->state == VSR_IO_STORE_FAILED);
        CHECK(h.store->error == error && h.store->waiting == 0);
        expect_completion(held, VSR_IO_FAILED);
        expect_completion(sync_op, VSR_IO_FAILED);
        expect_no_completion();
        CHECK(vsr_io_store_store(h.store, 400,
                                 &txn_append(sequence, 1, 8)->store) == VSR_OK);
        expect_completion(400, VSR_IO_FAILED);
        if (kind == 2) {
            harness_complete(pending_of(VSR_IO_SQE_WRITE));
        }
        h.now += UINT64_C(10000000000);
        harness_poll();
        CHECK(harness_prepare() == 0);
        expect_no_completion();
        vsr_io_store_status(h.store, &status);
        CHECK(status.error == error && status.waiting == 0);
        CHECK(vsr_io_store_close(h.store) == VSR_OK);
        harness_close();
    }
}

/* vsr_io_store_media over transactions 1, flushed, and 2, whose write or
 * whose flush ends with `error` (`fail_flush`): a sequence is on media once its
 * flush completed, or its write in DSYNC mode, and stays so whatever the
 * store's state. A later one gets there once the disk works again, and never
 * when the store is fenced. */
static void media_case(uint8_t sync_mode, int32_t error, bool fail_flush)
{
    bool fenced = vsr_io_store_fault(error) == VSR_IO_STORE_FAULT_ERROR;
    struct config c = base_config();
    uint64_t sync_op;

    c.sync_mode = sync_mode;
    harness_open(&c);
    CHECK(vsr_io_store_media(h.store, 0) == VSR_IO_OK);
    harness_start(VSR_START_NEW);
    CHECK(vsr_io_store_media(h.store, 0) == VSR_IO_OK);
    CHECK(vsr_io_store_media(h.store, 1) == VSR_IO_RETRY);
    CHECK(vsr_io_store_media(h.store, UINT64_MAX) == VSR_IO_RETRY);
    /* Stored, then written. */
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    CHECK(vsr_io_store_media(h.store, 1) == VSR_IO_RETRY);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(h.store->written == 1);
    CHECK(vsr_io_store_media(h.store, 1) ==
          (sync_mode == VSR_IO_SYNC_DSYNC ? VSR_IO_OK : VSR_IO_RETRY));
    /* Flushed. */
    sync_op = submit_sync(1);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    CHECK(vsr_io_store_media(h.store, 1) == VSR_IO_OK);
    CHECK(vsr_io_store_media(h.store, 2) == VSR_IO_RETRY);
    CHECK(vsr_io_store_media(h.store, UINT64_MAX) == VSR_IO_RETRY);
    /* The error. */
    expect_completion(submit(txn_append(2, 1, 50)), VSR_IO_OK);
    if (fail_flush) {
        harness_run();
        CHECK(h.store->written == 2);
    }
    sync_op = submit_sync(2);
    harness_poll();
    CHECK(harness_prepare() == 1);
    harness_complete_with(
        pending_of(fail_flush ? VSR_IO_SQE_FSYNC : VSR_IO_SQE_WRITE), error);
    CHECK(h.store->error == (fenced ? error : 0));
    CHECK(h.store->waiting == (fenced ? 0 : -error));
    CHECK(h.store->state ==
          (fenced ? VSR_IO_STORE_FAILED : VSR_IO_STORE_READY));
    CHECK(vsr_io_store_media(h.store, 0) == VSR_IO_OK);
    CHECK(vsr_io_store_media(h.store, 1) == VSR_IO_OK);
    CHECK(vsr_io_store_media(h.store, 2) ==
          (fenced ? VSR_IO_FAILED : VSR_IO_RETRY));
    CHECK(vsr_io_store_media(h.store, UINT64_MAX) ==
          (fenced ? VSR_IO_FAILED : VSR_IO_RETRY));
    harness_run();
    expect_completion(sync_op, fenced ? VSR_IO_FAILED : VSR_IO_OK);
    CHECK(vsr_io_store_media(h.store, 2) ==
          (fenced ? VSR_IO_FAILED : VSR_IO_OK));
    harness_close();
}

static void test_media(void)
{
    static const int32_t errors[2] = {-EIO, -EBADF};

    for (uint32_t i = 0; i < 2; ++i) {
        media_case(VSR_IO_SYNC_FDATASYNC, errors[i], false);
        media_case(VSR_IO_SYNC_FDATASYNC, errors[i], true);
        media_case(VSR_IO_SYNC_DSYNC, errors[i], false);
    }
}

/* close is EBUSY while a write, a flush or a file operation is out. */
static void test_close(void)
{
    struct config c = base_config();
    uint32_t at;

    harness_open(&c);
    CHECK(vsr_io_store_close(h.store) == VSR_OK); /* Never opened. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    CHECK(vsr_io_store_close(h.store) == VSR_EBUSY);
    at = pending_of(VSR_IO_SQE_WRITE);
    submit_sync(1);
    harness_complete(at);
    CHECK(vsr_io_store_close(h.store) == VSR_OK); /* The flush is not out. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    submit_sync(1);
    harness_poll();
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(harness_prepare() == 1);
    CHECK(pending_of(VSR_IO_SQE_FSYNC) != NONE);
    CHECK(vsr_io_store_close(h.store) == VSR_EBUSY);
    harness_complete(pending_of(VSR_IO_SQE_FSYNC));
    CHECK(vsr_io_store_close(h.store) == VSR_OK);
    harness_close();
}

/* The indexes on an empty store: a malformed LOAD is EINVAL, RECLAIM
 * completes, nothing waits for a base. */
static void test_empty_index(void)
{
    struct config c = base_config();
    struct vsr_store_read read;
    struct vsr_id id = {1, 2};

    harness_open(&c);
    harness_start(VSR_START_NEW);
    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_LOG;
    CHECK(vsr_io_store_load(h.store, 50, &read) == VSR_EINVAL);
    CHECK(vsr_io_store_reclaim(h.store, 51, 1) == VSR_OK);
    expect_completion(51, VSR_IO_OK);
    CHECK(!vsr_io_store_base_wanted(h.store, &id, NULL));
    CHECK(vsr_io_store_free_floor(h.store) == 0); /* Nothing on media. */
    expect_no_completion();
    harness_close();
}

/* -------------------------------------------------------------------------
 * Indexes, loads, reclaim, freeing, clients, captures
 * ---------------------------------------------------------------------- */

static const struct vsr_io_op_ref *op_ref(uint64_t op)
{
    return &h.store->ops[op % h.options.max_entries];
}

static const struct vsr_io_client *client_of(struct vsr_id id)
{
    for (uint32_t i = 0; i < h.store->clients_capacity; ++i) {
        const struct vsr_io_client *entry = &h.store->clients[i];

        if (entry->id.hi == id.hi && entry->id.lo == id.lo) {
            return entry;
        }
    }
    return NULL;
}

/* Appends records (written before the next) until the record of
 * sequence 1 left the ring. */
static uint64_t evict_first(uint64_t sequence)
{
    struct vsr_io_piece piece;
    uint64_t first = 2 * BLOCK + h.header_bytes;

    while (vsr_io_store_hot(h.store, first, (uint32_t)txns[1].bytes, &piece)) {
        expect_completion(submit(txn_append(sequence, 4, 200)), VSR_IO_OK);
        harness_run();
        sequence++;
        CHECK(sequence < 256);
    }
    return sequence;
}

/* The op ring after APPENDs by two clients, LOG and REQUEST loads at the
 * current and an older sequence, TRUNCATE moving versions and fixing the
 * retained entries, RETRY for a REQUEST behind a TRUNCATE, RECLAIM
 * dropping the versions. */
static void test_index_ops(void)
{
    struct config c = base_config();
    struct vsr_id a = {0xA, 1};
    struct vsr_id b = {0xB, 1};
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    struct vsr_store_read read;
    uint32_t lease = NONE;
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append_client(1, 2, 20, a, 1)), VSR_IO_OK);
    expect_completion(submit(txn_append_client(2, 1, 20, b, 10)), VSR_IO_OK);
    expect_completion(submit(txn_append_client(3, 2, 20, a, 3)), VSR_IO_OK);
    CHECK(h.store->log_begin == 1 && h.store->log_end == 6);
    CHECK(h.store->retained_begin == 1 && h.store->clients_count == 2);
    CHECK(op_ref(5)->op == 5 && op_ref(5)->sequence == 3 &&
          op_ref(5)->index == 1 && op_ref(5)->previous == 4);
    CHECK(op_ref(4)->previous == 2 && op_ref(2)->previous == 1 &&
          op_ref(1)->previous == 0 && op_ref(3)->previous == 0);
    CHECK(op_ref(3)->client.hi == 0xB && op_ref(3)->change == 0);
    CHECK(client_of(a)->retained == 5 && client_of(b)->retained == 3);
    /* REQUEST at the current sequence, and at the one before
     * (decisions/one-client-record-version: the previous link). */
    op = load_request(3, a);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && loaded->sequence == 3 && loaded->next == 0);
    check_entry(loaded->items, &txns[3], 1);
    check_copied(loaded->items, lease);
    release_lease(lease);
    op = load_request(2, a);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    check_entry(loaded->items, &txns[1], 1);
    release_lease(lease);
    op = load_request(3, b);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    check_entry(loaded->items, &txns[2], 0);
    release_lease(lease);
    /* LOG: hot across records, the count and byte bounds, the ends. */
    op = load_log(3, 1, 6, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 5);
    entries = loaded->items;
    check_entry(&entries[0], &txns[1], 0);
    check_entry(&entries[1], &txns[1], 1);
    check_entry(&entries[2], &txns[2], 0);
    check_entry(&entries[3], &txns[3], 0);
    release_lease(lease);
    op = load_log(3, 5, 6, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && loaded->next == 6);
    check_entry(loaded->items, &txns[3], 1);
    release_lease(lease);
    op = load_log(3, 1, 6, 4, 30); /* One entry of 20 fits, two do not. */
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && loaded->next == 2);
    release_lease(lease);
    op = load_log(3, 6, 6, 4, limits.message_bytes); /* Empty range. */
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 0 && loaded->next == 6 && loaded->items == NULL);
    release_lease(lease);
    op = load_log(3, 6, 9, 4, limits.message_bytes);
    expect_loaded(op, VSR_IO_NOT_FOUND, &lease);
    op = load_log(2, 4, 6, 4, limits.message_bytes); /* Not yet at 2. */
    expect_loaded(op, VSR_IO_NOT_FOUND, &lease);
    op = load_log(2, 1, 6, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 3 && loaded->next == 4);
    release_lease(lease);
    /* Malformed loads are the caller's bug. */
    read = read_of(VSR_LOAD_LOG, 4, a);
    CHECK(vsr_io_store_load(h.store, 70, &read) == VSR_EINVAL); /* > readable */
    read = read_of(VSR_LOAD_RECOVERY, 3, a);
    CHECK(vsr_io_store_load(h.store, 70, &read) == VSR_EINVAL);
    read = read_of(VSR_LOAD_LOG, 3, a);
    read.first = 5;
    read.end = 4;
    CHECK(vsr_io_store_load(h.store, 70, &read) == VSR_EINVAL);
    read.end = 6;
    read.max_count = limits.batch_entries + 1;
    CHECK(vsr_io_store_load(h.store, 70, &read) == VSR_EINVAL);
    CHECK(vsr_io_store_load(h.store, 0, &read) == VSR_EINVAL);
    CHECK(vsr_io_store_load(h.store, 70, NULL) == VSR_EINVAL);
    expect_no_completion();
    /* TRUNCATE at 4 with a new op 4: the versions of 4 and 5 move to the
     * table, a's retained entry falls back to 2. */
    expect_completion(submit(txn_truncate(4, 4, 1, 20)), VSR_IO_OK);
    CHECK(h.store->log_end == 5 && h.store->versions_count == 2);
    CHECK(op_ref(4)->sequence == 4 && op_ref(5)->op == 0);
    CHECK(client_of(a)->retained == 2 && h.store->reindexed == 4);
    for (uint32_t i = 0; i < 2; ++i) {
        const struct vsr_io_version *v = &h.store->versions[i];

        CHECK((v->op == 4 || v->op == 5) && v->appended == 3 &&
              v->truncated == 4 && v->client.hi == 0xA);
    }
    op = load_log(3, 4, 6, 4, limits.message_bytes); /* The old versions. */
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 2 && loaded->next == 6);
    entries = loaded->items;
    check_entry(&entries[0], &txns[3], 0);
    check_entry(&entries[1], &txns[3], 1);
    release_lease(lease);
    op = load_log(4, 4, 6, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && loaded->next == 5);
    check_entry(loaded->items, &txns[4], 0);
    release_lease(lease);
    op = load_request(3, a);
    expect_loaded(op, VSR_IO_RETRY, &lease);
    op = load_request(4, a);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    check_entry(loaded->items, &txns[1], 1);
    release_lease(lease);
    /* RECLAIM past the truncation: revision 3 can no longer be named;
     * the versions go once the media reaches the reclaimed revision
     * (decisions/freeing-floor), here with the SYNC of 4. */
    expect_completion(submit_reclaim(4), VSR_IO_OK);
    CHECK(h.store->versions_count == 2 && h.store->reclaim == 4);
    CHECK(h.store->reclaimed == h.store->flushed);
    read = read_of(VSR_LOAD_LOG, 3, a);
    read.end = 6;
    CHECK(vsr_io_store_load(h.store, 71, &read) == VSR_EINVAL);
    op = submit_sync(4);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->versions_count == 0 && h.store->reclaimed == 4);
    CHECK(vsr_io_store_reclaim(h.store, 72, 6) == VSR_EINVAL);
    expect_completion(submit_reclaim(2), VSR_IO_OK); /* Never backwards. */
    CHECK(h.store->reclaim == 4);
    expect_no_completion();
    harness_close();
}

/* The op ring at capacity fails the STORE with FAILED and fences, and so do a
 * completed client past max_clients and one past the table's two histories (an
 * invariant, decisions/core-admits-clients). Clients of entries alone may pass
 * max_clients. */
static void test_index_full(void)
{
    struct config c = base_config();
    uint64_t op;

    c.max_entries = 8;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 4, 8)), VSR_IO_OK);
    expect_completion(submit(txn_append(2, 4, 8)), VSR_IO_OK);
    op = submit(txn_append(3, 1, 8));
    expect_completion(op, VSR_IO_FAILED);
    CHECK(h.store->state == VSR_IO_STORE_FAILED);
    op = submit(txn_append(4, 1, 8)); /* Fenced: everything fails. */
    expect_completion(op, VSR_IO_FAILED);
    harness_close();

    for (uint32_t completed = 0; completed < 2; ++completed) {
        uint64_t number = 1;
        uint64_t entry = 1;

        c = base_config();
        c.max_clients = 2;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        for (uint32_t i = 0; i < 4; ++i) {
            struct vsr_id id = {0xA, i + 1};

            expect_completion(submit(txn_append_client(i + 1, 1, 8, id, 1)),
                              VSR_IO_OK);
        }
        CHECK(h.store->clients_count == 4);
        if (completed == 0) {
            struct vsr_id id = {0xA, 5};

            op = submit(txn_append_client(5, 1, 8, id, 1));
        } else {
            for (uint32_t i = 0; i < 2; ++i, ++entry) {
                struct vsr_id id = {0xA, i + 1};

                expect_completion(
                    submit(txn_clients(5 + i, 1, &id, &number, &entry, 8)),
                    VSR_IO_OK);
            }
            struct vsr_id id = {0xA, 3};

            op = submit(txn_clients(7, 1, &id, &number, &entry, 8));
        }
        expect_completion(op, VSR_IO_FAILED);
        CHECK(h.store->state == VSR_IO_STORE_FAILED);
        harness_close();
    }
}

/* A LOG load at `sequence` returns ops `first` to `first + 3`, the i-th of
 * them entry index[i] of the APPEND of from[i]. */
static void expect_log(uint64_t sequence, uint64_t first,
                       const struct txn *const from[4], const uint32_t index[4])
{
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    uint32_t lease = NONE;
    uint64_t op = load_log(sequence, first, first + 4, 4, limits.message_bytes);

    harness_run(); /* A cold load reads the disk. */
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == first + 4);
    entries = loaded->items;
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&entries[i], from[i], index[i]);
    }
    release_lease(lease);
}

/* A TRUNCATE that needs more rows of the versions table than are free is
 * held, not failed (decisions/truncate-waits-for-versions). The older
 * revisions stay readable meanwhile, and the RECLAIM that passes the earlier
 * TRUNCATE lets the STORE through: at once when that revision is on media,
 * else after a flush the store asks for itself, with no SYNC. */
static void test_truncate_waits_for_versions(void)
{
    for (uint32_t media = 0; media < 2; ++media) {
        struct config c = plain_config();
        uint64_t sync;
        uint64_t op;

        c.max_entries = 8;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        expect_completion(submit(txn_append(1, 4, 8)), VSR_IO_OK);
        expect_completion(submit(txn_append(2, 4, 8)), VSR_IO_OK);
        expect_completion(submit(txn_truncate(3, 3, 4, 8)), VSR_IO_OK);
        CHECK(h.store->log_end == 7 && h.store->versions_count == 6);
        harness_run();
        if (media == 0) {
            sync = submit_sync(3);
            harness_run();
            expect_completion(sync, VSR_IO_OK);
        }
        /* Ops 3 to 6 need four rows, two are free. */
        op = submit(txn_truncate(4, 3, 4, 8));
        harness_run();
        expect_no_completion();
        CHECK(h.store->state == VSR_IO_STORE_READY && h.store->readable == 3);
        expect_log(
            2, 3,
            (const struct txn *const[]){&txns[1], &txns[1], &txns[2], &txns[2]},
            (const uint32_t[]){2, 3, 0, 1});
        CHECK(disk.flushes == (media == 0 ? 1 : 0));
        expect_completion(submit_reclaim(3), VSR_IO_OK);
        if (media == 1) {
            expect_no_completion(); /* Revision 3 is not on media yet. */
            CHECK(h.store->syncs_count == 0 && h.store->flushed < 3);
            harness_run();
            CHECK(disk.flushes == 1 && h.store->flushed == 3);
        }
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->readable == 4 && h.store->log_end == 7);
        for (uint32_t revision = 3; revision <= 4; ++revision) {
            const struct txn *t = &txns[revision];

            expect_log(revision, 3, (const struct txn *const[]){t, t, t, t},
                       (const uint32_t[]){0, 1, 2, 3});
        }
        expect_no_completion();
        harness_close();
    }
}

/* Cold LOADs: one read at a time into a pool slab the lease then holds,
 * the batch cut to a slab, a short read, a fence with a read in flight. */
static void test_load_cold(void)
{
    struct config c = base_config();
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    const struct vsr_blob *body;
    uint64_t header_bytes;
    uint64_t max_record;
    uint64_t sequence;
    uint64_t data;
    uint64_t op;
    uint64_t op2;
    uint32_t lease = NONE;
    uint32_t free_slabs;
    uint32_t at;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 64 * max_record, BLOCK);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    data = 2 * BLOCK + h.header_bytes;
    expect_completion(submit(txn_append(1, 4, 200)), VSR_IO_OK);
    harness_run();
    sequence = evict_first(2);
    free_slabs = h.io->pool.free_count;
    /* The read: block aligned, fixed file and buffer, into the pool. */
    op = load_log(sequence - 1, 1, 5, 4, limits.message_bytes);
    expect_no_completion();
    CHECK(h.store->loads_count == 1);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_READ);
    CHECK(at != NONE && h.pending[at].sqe.fd == disk.slot);
    CHECK(h.pending[at].sqe.flags ==
          (VSR_IO_SQE_FIXED_FILE | VSR_IO_SQE_FIXED_BUFFER));
    CHECK(h.pending[at].sqe.offset == data / BLOCK * BLOCK);
    CHECK(h.pending[at].sqe.length ==
          round_up(data + txns[1].bytes, BLOCK) - data / BLOCK * BLOCK);
    CHECK(in_pool(h.pending[at].sqe.addr, h.pending[at].sqe.length));
    CHECK(h.io->pool.free_count == free_slabs - 1);
    CHECK(h.store->cold_active == 1);
    harness_complete(at);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 5 &&
          loaded->sequence == sequence - 1);
    entries = loaded->items;
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&entries[i], &txns[1], i);
    }
    body = entries[0].body;
    CHECK(in_pool(body->spans[0].data, (size_t)body->size));
    CHECK(h.replica->leases[lease].slab != NONE);
    CHECK(h.io->pool.free_count == free_slabs - 1);
    release_lease(lease);
    CHECK(h.io->pool.free_count == free_slabs);
    /* Two cold loads: the second reads only after the first completed;
     * a hot one passes them (test_load_hot_passes_reading). */
    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    op2 = load_log(sequence - 1, 3, 4, 1, limits.message_bytes);
    CHECK(harness_prepare() == 1);
    CHECK(harness_prepare() == 0);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    check_entry(loaded->items, &txns[1], 0);
    release_lease(lease);
    expect_no_completion();
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    loaded = expect_loaded(op2, VSR_IO_OK, &lease);
    check_entry(loaded->items, &txns[1], 2);
    release_lease(lease);
    /* A short read leaves the record incomplete: CORRUPT, slab back. */
    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    CHECK(harness_prepare() == 1);
    disk.short_read = 8;
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_loaded(op, VSR_IO_CORRUPT, &lease);
    CHECK(h.io->pool.free_count == free_slabs);
    CHECK(h.store->state == VSR_IO_STORE_READY);
    /* A fence with the read in flight: the load fails at once and the
     * slab returns when the read completes. */
    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    expect_completion(submit(txn_append(sequence, 1, 8)), VSR_IO_OK);
    CHECK(harness_prepare() == 2);
    disk.fail_write = -EBADF;
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(h.store->state == VSR_IO_STORE_FAILED);
    expect_completion(op, VSR_IO_FAILED);
    CHECK(h.io->pool.free_count == free_slabs - 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    CHECK(h.io->pool.free_count == free_slabs && h.store->cold_active == 0);
    harness_close();
}

/* -------------------------------------------------------------------------
 * Hot loads: a copy in a slab (decisions/hot-load-copies)
 * ---------------------------------------------------------------------- */

/* Limits whose records reach a third of a slab: four entries of up to 768
 * bytes. */
static void set_record_limits(void)
{
    limits.batch_entries = 4;
    limits.command_bytes = 768;
    limits.message_bytes = 3136;
    limits.pinned_payload_bytes = 4096;
}

/* Takes every FREE slab of the pool, as other users of it would. */
static uint32_t slabs_take(uint32_t *held)
{
    uint32_t n = 0;

    while (n < SLABS) {
        uint32_t slab = vsr_io_pool_acquire(&h.io->pool, false);

        if (slab == NONE) {
            break;
        }
        held[n++] = slab;
    }
    CHECK(h.io->pool.free_count == 0);
    return n;
}

/* A hot LOG load is answered from a copy of its records in a slab, cut
 * before the record that would not fit it, never before the first. Records 1,
 * 2 and 3 of four entries each hold, in turn, the current versions of ops 1,
 * 2 and 3 (record 2 truncates at 2, record 3 at 3), and two of them fit a
 * slab where three do not: a load of ops 1 to 3 gets two entries and `next`
 * 3. The entries of one record are copied once: ops 3 to 6 are four entries
 * of one record, which four copies would not fit. RELEASE alone returns the
 * slab. */
static void test_load_hot_copy(void)
{
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    struct config c;
    uint32_t lease = NONE;
    uint32_t free_slabs;
    uint32_t slab;
    uint64_t op;

    set_record_limits();
    c = base_config();
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 4, BODY_MAX)), VSR_IO_OK);
    harness_run();
    expect_completion(submit(txn_truncate(2, 2, 4, BODY_MAX)), VSR_IO_OK);
    harness_run();
    expect_completion(submit(txn_truncate(3, 3, 4, BODY_MAX)), VSR_IO_OK);
    CHECK(txns[1].bytes + txns[2].bytes <= SLAB_BYTES &&
          txns[1].bytes + txns[2].bytes + txns[3].bytes > SLAB_BYTES);
    free_slabs = h.io->pool.free_count;
    op = load_log(3, 1, 4, 3, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 2 && loaded->next == 3 && loaded->sequence == 3);
    entries = loaded->items;
    check_entry(&entries[0], &txns[1], 0);
    check_entry(&entries[1], &txns[2], 0);
    check_copied(&entries[0], lease);
    check_copied(&entries[1], lease);
    slab = h.replica->leases[lease].slab;
    CHECK(h.io->pool.free_count == free_slabs - 1);
    release_lease(lease); /* No call into the store. */
    CHECK(h.io->pool.free_count == free_slabs &&
          h.io->pool.entries[slab].state == VSR_IO_SLAB_FREE);
    /* The first record fits whatever follows it, and the cut moves on. */
    op = load_log(3, 3, 4, 3, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && loaded->next == 4);
    check_entry(loaded->items, &txns[3], 0);
    release_lease(lease);
    /* Several entries of one record: one copy of it. */
    op = load_log(3, 3, 7, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 7);
    entries = loaded->items;
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&entries[i], &txns[3], i);
        check_copied(&entries[i], lease);
    }
    release_lease(lease);
    /* Entries of two records. */
    op = load_log(3, 2, 6, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 6);
    entries = loaded->items;
    check_entry(&entries[0], &txns[2], 0);
    for (uint32_t i = 1; i < 4; ++i) {
        check_entry(&entries[i], &txns[3], i - 1);
    }
    release_lease(lease);
    CHECK(h.io->pool.free_count == free_slabs);
    harness_run();
    harness_close();
}

/* A hot LOAD that finds no FREE slab, or no free lease, stays in its queue:
 * nothing completes and no cold read is issued, though the bytes are in the
 * ring. It completes at the poll after one is freed. When its
 * records left the ring meanwhile it is read cold. */
static void test_load_hot_waits(void)
{
    const struct vsr_loaded *loaded;
    struct config c = base_config();
    uint32_t held[SLABS];
    uint32_t leases_held[REGIONS];
    uint32_t lease = NONE;
    uint32_t slabs;
    uint32_t taken;
    uint64_t sequence;
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 4, 200)), VSR_IO_OK);
    harness_run();
    /* No FREE slab. */
    slabs = slabs_take(held);
    op = load_log(1, 1, 5, 4, limits.message_bytes);
    expect_no_completion();
    CHECK(h.store->loads_count == 1 && h.store->cold_active == 0);
    CHECK(harness_prepare() == 0 && pending_of(VSR_IO_SQE_READ) == NONE);
    harness_poll();
    expect_no_completion();
    vsr_io_pool_release(&h.io->pool, held[--slabs]);
    CHECK(h.store->loads_count == 1);
    harness_poll();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && h.store->loads_count == 0);
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&((const struct vsr_entry *)loaded->items)[i], &txns[1], i);
    }
    release_lease(lease);
    /* No free lease. */
    taken = 0;
    while ((lease = vsr_io_lease_alloc(h.replica, NONE)) != NONE) {
        leases_held[taken++] = lease;
    }
    CHECK(taken == REGIONS && h.replica->leases_free == 0);
    op = load_log(1, 1, 5, 4, limits.message_bytes);
    expect_no_completion();
    CHECK(h.store->loads_count == 1 && h.store->cold_active == 0);
    CHECK(harness_prepare() == 0 && pending_of(VSR_IO_SQE_READ) == NONE);
    harness_poll();
    expect_no_completion();
    vsr_io_lease_release(h.replica, leases_held[--taken]);
    harness_poll();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4);
    release_lease(lease);
    /* The records leave the ring while the load waits: it is read cold. */
    leases_held[taken++] = vsr_io_lease_alloc(h.replica, NONE);
    held[slabs++] = vsr_io_pool_acquire(&h.io->pool, false);
    CHECK(h.replica->leases_free == 0 && h.io->pool.free_count == 0);
    op = load_log(1, 1, 5, 4, limits.message_bytes);
    expect_no_completion();
    sequence = evict_first(2);
    expect_no_completion();
    CHECK(h.store->loads_count == 1 && h.store->cold_active == 0);
    vsr_io_lease_release(h.replica, leases_held[--taken]); /* A spare. */
    vsr_io_pool_release(&h.io->pool, held[--slabs]);
    harness_poll();
    CHECK(harness_prepare() == 1 && pending_of(VSR_IO_SQE_READ) != NONE);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 5);
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&((const struct vsr_entry *)loaded->items)[i], &txns[1], i);
    }
    CHECK(sequence > 2);
    release_lease(lease);
    while (taken > 0) {
        vsr_io_lease_release(h.replica, leases_held[--taken]);
    }
    while (slabs > 0) {
        vsr_io_pool_release(&h.io->pool, held[--slabs]);
    }
    harness_run();
    harness_close();
}

/* An empty result takes a lease and no slab: it completes while no slab is
 * FREE, a LOG range with nothing in it as much as a CLIENT with no record. */
static void test_load_empty_no_slab(void)
{
    const struct vsr_loaded *loaded;
    struct config c = base_config();
    struct vsr_id unknown = {0xE, 1};
    uint32_t held[SLABS];
    uint32_t lease = NONE;
    uint32_t slabs;
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 2, 8)), VSR_IO_OK);
    slabs = slabs_take(held);
    op = load_log(1, 3, 3, 4, limits.message_bytes);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 0 && loaded->next == 3 && loaded->items == NULL);
    CHECK(h.replica->leases[lease].slab == NONE);
    release_lease(lease);
    op = load_client(1, unknown);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 0 && h.replica->leases[lease].slab == NONE);
    release_lease(lease);
    CHECK(h.io->pool.free_count == 0 && h.store->loads_count == 0);
    while (slabs > 0) {
        vsr_io_pool_release(&h.io->pool, held[--slabs]);
    }
    harness_run();
    harness_close();
}

/* CLIENTS records and CLIENT loads: the latest completed record, RETRY
 * for a load behind it (decisions/one-client-record-version), older results
 * ignored, a contradicting record CORRUPT. */
static void test_clients(void)
{
    struct config c = base_config();
    struct vsr_id ids[4] = {{0xA, 1}, {0xB, 1}, {0xC, 1}, {0xD, 1}};
    uint64_t numbers[4] = {1, 1, 0, 0};
    uint64_t ops[4] = {1, 2, 0, 0};
    const struct vsr_loaded *loaded;
    const struct vsr_client_record *record;
    uint32_t lease = NONE;
    uint64_t op;

    c.max_clients = 3;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_clients(1, 2, ids, numbers, ops, 8)),
                      VSR_IO_OK);
    CHECK(h.store->clients_count == 2 && h.store->clients_sequence == 1);
    CHECK(client_of(ids[0])->current.number == 1 &&
          client_of(ids[0])->current.sequence == 1 &&
          client_of(ids[1])->current.index == 1);
    op = load_client(1, ids[0]);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && loaded->next == 0);
    record = loaded->items;
    CHECK(record->request.number == 1 && record->op == 1 &&
          record->result.data.size == 8 &&
          memcmp(record->result.data.spans[0].data, txns[1].results[0], 8) ==
              0);
    CHECK(h.replica->leases[lease].slab != NONE &&
          in_pool(record->result.data.spans[0].data, 8));
    release_lease(lease);
    op = load_client(1, ids[3]); /* Unknown: a count-zero success. */
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 0 && loaded->items == NULL);
    release_lease(lease);
    numbers[0] = 2;
    ops[0] = 3;
    expect_completion(submit(txn_clients(2, 1, ids, numbers, ops, 8)),
                      VSR_IO_OK);
    op = load_client(1, ids[0]);
    expect_loaded(op, VSR_IO_RETRY, &lease);
    op = load_client(2, ids[0]);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    record = loaded->items;
    CHECK(record->request.number == 2 && record->op == 3);
    release_lease(lease);
    numbers[0] = 1;
    ops[0] = 1;
    expect_completion(submit(txn_clients(3, 1, ids, numbers, ops, 8)),
                      VSR_IO_OK); /* Replayed: ignored. */
    CHECK(client_of(ids[0])->current.number == 2);
    /* An APPEND indexes its client. */
    expect_completion(submit(txn_append_client(4, 1, 8, ids[3], 5)), VSR_IO_OK);
    CHECK(client_of(ids[3])->retained == 1 && h.store->clients_count == 3);
    /* Same number, another op: CORRUPT, fenced. */
    numbers[0] = 2;
    ops[0] = 99;
    op = submit(txn_clients(5, 1, ids, numbers, ops, 8));
    expect_completion(op, VSR_IO_CORRUPT);
    CHECK(h.store->state == VSR_IO_STORE_FAILED);
    op = load_client(5, ids[0]);
    expect_loaded(op, VSR_IO_FAILED, &lease);
    harness_close();
}

/* The freeing floor with each term binding in turn: the oldest retained
 * record, the RECLAIM revision, a capture, the client base under a CLIENTS
 * change, a kept version. Without a CLIENTS change above it the base doesn't
 * bind. */
static void test_floor(void)
{
    struct config c = base_config();
    struct vsr_id a = {0xA, 1};
    struct vsr_id b = {0xB, 1};
    struct vsr_id x = {0x51, 1};
    struct vsr_id y = {0x52, 1};
    struct vsr_id none = {0, 0};
    struct vsr_io_client_snapshot out[8];
    uint64_t numbers[1] = {1};
    uint64_t ops[1] = {1};

    c.sync_mode = VSR_IO_SYNC_DSYNC; /* Every record on media once written:
                                         the terms apply as they are set
                                         (decisions/freeing-floor). */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    CHECK(vsr_io_store_free_floor(h.store) == 0); /* No RECLAIM yet. */
    expect_completion(submit(txn_append_client(1, 2, 16, a, 1)), VSR_IO_OK);
    expect_completion(submit(txn_append_client(2, 1, 16, b, 1)), VSR_IO_OK);
    harness_run();
    expect_completion(submit(txn_append_client(3, 1, 16, a, 3)), VSR_IO_OK);
    expect_completion(submit_reclaim(2), VSR_IO_OK);
    harness_run();
    CHECK(vsr_io_store_free_floor(h.store) == 1); /* Op 1's record. */
    vsr_io_store_base_set(h.store, x, 3); /* No records: nothing lower. */
    CHECK(h.store->client_base == 3);
    CHECK(vsr_io_store_free_floor(h.store) == 1); /* Op 1's record. */
    expect_completion(submit(txn_trim(4, 3)), VSR_IO_OK);
    harness_run();
    CHECK(h.store->log_begin == 3 && h.store->retained_begin == 1);
    CHECK(client_of(a)->retained == 4 && client_of(b)->retained == 3);
    CHECK(vsr_io_store_free_floor(h.store) == 1);
    expect_completion(submit_reclaim(4), VSR_IO_OK);
    CHECK(h.store->retained_begin == 3 && op_ref(1)->op == 0);
    CHECK(vsr_io_store_free_floor(h.store) == 2); /* Op 3's record. */
    expect_completion(submit(txn_trim(5, 5)), VSR_IO_OK);
    harness_run();
    CHECK(client_of(a) == NULL && client_of(b) == NULL);
    expect_completion(submit_reclaim(6), VSR_IO_OK);
    CHECK(h.store->log_begin == 5 && h.store->log_end == 5);
    /* The base, 3, has no CLIENTS change above it and doesn't bind: RECLAIM
     * 6 does, as far as the media, 5. */
    CHECK(h.store->client_base_floor == 3 && h.store->clients_sequence == 0);
    CHECK(vsr_io_store_free_floor(h.store) == 5);
    vsr_io_store_base_set(h.store, x, 5);
    CHECK(vsr_io_store_free_floor(h.store) == 5);
    expect_completion(submit(txn_append_client(6, 1, 16, a, 9)), VSR_IO_OK);
    expect_completion(submit(txn_trim(7, 6)), VSR_IO_OK);
    harness_run();
    CHECK(client_of(a) == NULL); /* Its retained entry was trimmed. */
    expect_completion(submit_reclaim(7), VSR_IO_OK);
    vsr_io_store_base_set(h.store, x, 7);
    CHECK(vsr_io_store_free_floor(h.store) == 7); /* RECLAIM. */
    /* A capture: its floor is the oldest record it copies. */
    expect_completion(submit(txn_clients(8, 1, &a, numbers, ops, 8)),
                      VSR_IO_OK);
    harness_run();
    expect_completion(submit_reclaim(9), VSR_IO_OK);
    CHECK(vsr_io_store_snapshot_clients(h.store, out, 8) == 1);
    CHECK(out[0].id.hi == 0xA && out[0].record.sequence == 8);
    CHECK(h.store->capture_floor == 8);
    CHECK(vsr_io_store_free_floor(h.store) == 8); /* Base 7 + 1 too. */
    vsr_io_store_capture_offset(h.store, a, 100);
    vsr_io_store_capture_end(h.store, y, 8);
    CHECK(h.store->capture_floor == UINT64_MAX);
    vsr_io_store_base_set(h.store, y, 9);
    CHECK(h.store->client_base == 9 && client_of(a)->base_offset == 100);
    CHECK(vsr_io_store_free_floor(h.store) == 8); /* RECLAIM 9 as far as 8. */
    CHECK(vsr_io_store_snapshot_clients(h.store, out, 8) == 1);
    CHECK(vsr_io_store_free_floor(h.store) == 8); /* The capture. */
    vsr_io_store_capture_end(h.store, none, 0);   /* Abandoned. */
    CHECK(vsr_io_store_free_floor(h.store) == 8);
    vsr_io_store_base_set(h.store, x, 9); /* A file not covering a. */
    CHECK(h.store->client_base == 7);
    CHECK(vsr_io_store_free_floor(h.store) == 8);
    expect_completion(submit(txn_append(9, 1, 16)), VSR_IO_OK);
    expect_completion(submit(txn_append(10, 1, 16)), VSR_IO_OK);
    harness_run();
    /* The base alone: a's record, at 8, is in no base file. */
    CHECK(h.store->reclaimed == 9 && op_ref(6)->sequence == 9);
    CHECK(vsr_io_store_free_floor(h.store) == 8); /* Base 7 + 1. */
    expect_completion(submit(txn_truncate(11, 6, 0, 0)), VSR_IO_OK);
    harness_run();
    CHECK(h.store->versions_count == 2 && h.store->log_end == 6);
    vsr_io_store_capture_offset(h.store, a, 100);
    vsr_io_store_base_set(h.store, y, 11);
    CHECK(h.store->client_base == 11);
    expect_completion(submit_reclaim(10), VSR_IO_OK);
    CHECK(h.store->versions_count == 2);
    /* A kept version binds below everything else. */
    CHECK(vsr_io_store_free_floor(h.store) == 9); /* Op 6's version. */
    expect_completion(submit_reclaim(11), VSR_IO_OK);
    CHECK(h.store->versions_count == 0);
    CHECK(vsr_io_store_free_floor(h.store) == 11);
    expect_no_completion();
    harness_close();
}

/* Freeing: a sealed slot below the floor is freed at RECLAIM, its
 * extents die, the superblock names the new start before the slot is
 * reused, a STORE needing the slot waits for that write, and the reuse
 * rewrites the slot's blocks (the model forgets a freed slot). */
static void test_free_segments(void)
{
    struct config c = base_config();
    struct vsr_io_wire_superblock superblock;
    struct vsr_id client = {0xC, 1};
    struct vsr_id x = {0x51, 1};
    struct vsr_io_piece piece;
    uint64_t one = 1;
    uint64_t sequence = 3;
    uint64_t sealed_at;
    uint64_t held;
    uint32_t at;

    c.segments = 2;
    c.max_segments = 2;
    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes += c.segment_bytes;
    /* Written is on media (decisions/freeing-floor). */
    c.sync_mode = VSR_IO_SYNC_DSYNC;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 4, 128)), VSR_IO_OK);
    expect_completion(submit(txn_clients(2, 1, &client, &one, &one, 16)),
                      VSR_IO_OK);
    while (h.store->current == 0) {
        expect_completion(submit(txn_append(sequence, 4, 128)), VSR_IO_OK);
        sequence++;
    }
    harness_run();
    sealed_at = h.store->segments[0].last_sequence;
    CHECK(vsr_io_store_hot(h.store, slot_offset(0) + h.header_bytes,
                           (uint32_t)txns[1].bytes, &piece));
    /* Nothing frees while the floors keep slot 0. */
    vsr_io_store_free_segments(h.store);
    CHECK(h.store->segments[0].number == 1);
    expect_completion(submit(txn_trim(sequence, h.store->log_end)), VSR_IO_OK);
    harness_run();
    sequence++;
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    CHECK(h.store->segments[0].number == 1); /* Client base 0. */
    CHECK(vsr_io_store_free_floor(h.store) == 1);
    harness_capture(x);
    vsr_io_store_base_set(h.store, x, sequence - 1);
    /* The RECLAIM of readable + 1 applies as far as the media. */
    CHECK(vsr_io_store_free_floor(h.store) == sequence - 1);
    CHECK(sealed_at < sequence - 1);
    vsr_io_store_free_segments(h.store);
    CHECK(h.store->segments[0].number == 0 &&
          h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
    CHECK(h.store->start_segment == 2 && h.store->start_slot == 1);
    CHECK(h.store->superblock_dirty == 1);
    CHECK(!vsr_io_store_hot(h.store, slot_offset(0) + h.header_bytes,
                            (uint32_t)txns[1].bytes, &piece));
    disk_forget_slot(slot_offset(0), c.segment_bytes);
    /* Fill slot 1: the STORE that needs a slot waits for the superblock
     * write, then reuses slot 0 as segment 3. */
    held = 0;
    while (h.store->stores_count == 0) {
        uint64_t op = submit(txn_append(sequence, 4, 128));

        if (h.store->stores_count == 0) {
            expect_completion(op, VSR_IO_OK);
        } else {
            held = op;
        }
        sequence++;
        CHECK(sequence < 128);
    }
    CHECK(h.store->state == VSR_IO_STORE_READY && held != 0);
    at = NONE;
    while (at == NONE) {
        CHECK(harness_prepare() >= 1);
        for (uint32_t i = 0; i < PENDING_MAX; ++i) {
            if (h.pending[i].state == 1 &&
                h.pending[i].sqe.opcode == VSR_IO_SQE_WRITE &&
                h.pending[i].sqe.offset < 2 * BLOCK) {
                at = i;
            }
        }
        if (at == NONE) {
            harness_complete(pending_of(VSR_IO_SQE_WRITE));
        }
    }
    harness_poll();
    expect_no_completion();
    harness_complete(at); /* The slot frees and is reused at once. */
    expect_completion(held, VSR_IO_OK);
    CHECK(h.store->current == 0 && h.store->segments[0].number == 3);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_HEADER);
    harness_run();
    read_superblock(h.store->superblock_next == 0 ? 1 : 0, &superblock);
    CHECK(superblock.start_segment == 2 && superblock.start_slot == 1);
    CHECK(scan_records(slot_offset(0) + h.header_bytes, h.store->file_head,
                       sequence - 1) == sequence - 1);
    expect_no_completion();
    harness_close();
}

/* A capture's snapshot and offsets, PUBLISH of the latest capture making
 * it the base, a CLIENT load from the base file, then the held
 * transactions: a PUBLISH of a foreign snapshot merging its file, a
 * RESTORE replacing the table, a base load that fails. */
static void test_capture_base(void)
{
    struct config c = base_config();
    struct vsr_id ids[2] = {{0xA, 1}, {0xB, 1}};
    struct vsr_id x = {0x51, 1};
    struct vsr_id y = {0x52, 1};
    struct vsr_id z = {0x53, 1};
    struct vsr_id w = {0x54, 1};
    struct vsr_id v = {0x55, 1};
    struct vsr_id defaults[2] = {{0x1000, 1}, {0x1001, 1}};
    uint64_t numbers[2] = {1, 1};
    uint64_t ops[2] = {1, 2};
    struct vsr_io_client_snapshot out[8];
    struct vsr_client_record records[2];
    struct vsr_io_wire_client_record wire;
    uint64_t offsets[2] = {0, 0};
    uint64_t header_bytes;
    uint64_t max_record;
    uint64_t sequence;
    uint64_t op;
    uint64_t wanted_sequence = 0;
    const struct vsr_loaded *loaded;
    const struct vsr_client_record *record;
    struct vsr_id wanted;
    struct vsr_io_piece piece;
    uint32_t lease = NONE;
    uint32_t at;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 64 * max_record, BLOCK);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_identity(1, VSR_MEMBER_FULL)), VSR_IO_OK);
    expect_completion(submit(txn_clients(2, 2, ids, numbers, ops, 8)),
                      VSR_IO_OK);
    expect_completion(submit(txn_append_client(3, 1, 16, ids[0], 2)),
                      VSR_IO_OK);
    CHECK(vsr_io_store_snapshot_clients(h.store, out, 8) == 2);
    CHECK(vsr_io_store_snapshot_clients(h.store, out, 1) == 2);
    CHECK(h.store->capture_floor == 2);
    for (uint32_t i = 0; i < 2; ++i) {
        records[i] = txns[2].records[out[i].id.hi == 0xA ? 0 : 1];
        CHECK(out[i].record.sequence == 2 &&
              out[i].record.offset == client_of(out[i].id)->current.offset);
    }
    base_file_write(records, 2, offsets);
    for (uint32_t i = 0; i < 2; ++i) {
        vsr_io_store_capture_offset(h.store, out[i].id, offsets[i]);
    }
    vsr_io_store_capture_end(h.store, x, 3);
    expect_completion(submit(txn_publish(4, x, 1)), VSR_IO_OK); /* No wait. */
    CHECK(h.store->client_base == 3 && h.store->client_base_id.hi == 0x51);
    CHECK(client_of(out[0].id)->base_offset == offsets[0]);
    CHECK(h.store->anchor.id.hi == 0x51 && h.store->anchor.op == 1);
    CHECK(h.store->anchor.manifest.size == 16 &&
          memcmp(h.store->anchor.manifest.spans[0].data, txns[4].manifest_bytes,
                 16) == 0);
    /* The record is still hot: read from the ring. */
    op = load_client(4, ids[0]);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1 && h.replica->leases[lease].slab != NONE);
    release_lease(lease);
    /* Once evicted: from the base file through its slot. */
    sequence = 5;
    while (vsr_io_store_hot(h.store, client_of(ids[0])->current.offset,
                            client_of(ids[0])->current.length, &piece)) {
        expect_completion(submit(txn_append(sequence, 4, 200)), VSR_IO_OK);
        harness_run();
        sequence++;
        CHECK(sequence < 256);
    }
    op = load_client(sequence - 1, ids[1]);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_READ);
    CHECK(at != NONE && h.pending[at].sqe.fd == BASE_SLOT);
    CHECK(h.pending[at].sqe.offset <= offsets[1] &&
          h.pending[at].sqe.offset + h.pending[at].sqe.length > offsets[1]);
    harness_complete(at);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    record = loaded->items;
    CHECK(record->request.client.hi == 0xB && record->request.number == 1 &&
          record->op == 2 && record->result.data.size == 8);
    CHECK(in_pool(record->result.data.spans[0].data, 8));
    release_lease(lease);
    /* A foreign PUBLISH waits for its file: b's newer record comes from
     * it, a keeps the log's newer one and lowers the base below it. */
    numbers[0] = 3;
    ops[0] = 7;
    expect_completion(submit(txn_clients(sequence, 1, ids, numbers, ops, 8)),
                      VSR_IO_OK);
    sequence++;
    op = submit(txn_publish(sequence, y, 3));
    expect_no_completion();
    CHECK(h.store->stores_count == 1);
    CHECK(vsr_io_store_base_wanted(h.store, &wanted, &wanted_sequence));
    CHECK(wanted.hi == 0x52 && wanted_sequence == sequence);
    vsr_io_store_base_begin(h.store);
    CHECK(!vsr_io_store_base_wanted(h.store, &wanted, NULL));
    memset(&wire, 0, sizeof(wire));
    wire.client_hi = 0xB;
    wire.client_lo = 1;
    wire.number = 4;
    wire.op = 9;
    CHECK(vsr_io_store_base_record(h.store, &wire, 300) == VSR_OK);
    wire.client_hi = 0xA;
    wire.number = 1; /* Older than a's record: not covered. */
    wire.op = 1;
    CHECK(vsr_io_store_base_record(h.store, &wire, 400) == VSR_OK);
    wire.number = 0;
    CHECK(vsr_io_store_base_record(h.store, &wire, 500) == VSR_EINVAL);
    vsr_io_store_base_end(h.store, y, sequence);
    expect_no_completion();
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->client_base_id.hi == 0x52 &&
          h.store->client_base == sequence - 2);
    CHECK(client_of(ids[1])->current.number == 4 &&
          client_of(ids[1])->current.sequence == 0 &&
          client_of(ids[1])->base_offset == 300);
    CHECK(client_of(ids[0])->current.number == 3 &&
          client_of(ids[0])->base_offset == UINT64_MAX);
    sequence++;
    /* A RESTORE replaces the table with the file's and rebuilds the
     * retained entries from the log above the checkpoint. */
    op = submit(txn_restore(sequence, z, 2, VSR_MEMBER_FULL));
    CHECK(vsr_io_store_base_wanted(h.store, &wanted, NULL) &&
          wanted.hi == 0x53);
    vsr_io_store_base_begin(h.store);
    wire.client_hi = 0xB;
    wire.number = 5;
    wire.op = 11;
    CHECK(vsr_io_store_base_record(h.store, &wire, 600) == VSR_OK);
    vsr_io_store_base_end(h.store, z, sequence);
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->log_begin == 3 && h.store->restored == sequence);
    CHECK(client_of(ids[1])->current.number == 5 &&
          client_of(ids[1])->base_offset == 600);
    CHECK(client_of(ids[0]) == NULL); /* Its only entry, op 1, is gone. */
    CHECK(client_of(defaults[0])->retained != 0 &&
          client_of(defaults[0])->current.number == 0);
    CHECK(h.store->clients_count == 3);
    CHECK(h.store->client_base == sequence && h.store->anchor.op == 2);
    sequence++;
    /* A witness needs no file: the table keeps only retained entries. */
    op = submit(txn_restore(sequence, w, 2, VSR_MEMBER_WITNESS));
    expect_completion(op, VSR_IO_OK);
    CHECK(client_of(ids[1]) == NULL && h.store->clients_count == 2);
    CHECK(client_of(defaults[1])->retained == h.store->log_end - 1);
    sequence++;
    expect_completion(submit(txn_hard(sequence, VSR_MEMBER_FULL)), VSR_IO_OK);
    sequence++;
    /* A base load that fails fails the transaction and fences. */
    op = submit(txn_publish(sequence, v, 3));
    CHECK(vsr_io_store_base_wanted(h.store, &wanted, NULL));
    vsr_io_store_base_resume(h.store, VSR_IO_CORRUPT);
    expect_completion(op, VSR_IO_CORRUPT);
    CHECK(h.store->state == VSR_IO_STORE_FAILED);
    harness_close();
}

/* The logical state reaches later segment headers and the superblock:
 * identity, hard state and the anchor. */
static void test_state_headers(void)
{
    struct config c = base_config();
    struct vsr_io_wire_superblock superblock;
    struct vsr_io_wire_segment fixed;
    struct vsr_store_identity identity;
    struct vsr_hard_state hard;
    struct vsr_checkpoint *checkpoint = NULL;
    struct vsr_io_bump region;
    struct vsr_id x = {0x51, 1};
    const struct txn *t;
    uint64_t sequence = 3;
    uint32_t at;

    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes += c.segment_bytes;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    t = txn_identity(1, VSR_MEMBER_WITNESS);
    txns[1].hard.recovery_owed = 1;
    expect_completion(submit(t), VSR_IO_OK);
    CHECK(h.store->identity_set && h.store->hard.role == VSR_MEMBER_WITNESS);
    CHECK(h.store->superblock_dirty == 1);
    expect_completion(submit(txn_publish(2, x, 7)), VSR_IO_OK);
    CHECK(harness_prepare() >= 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    while (h.pending[at].sqe.offset >= 2 * BLOCK) {
        harness_complete(at);
        harness_prepare();
        at = pending_of(VSR_IO_SQE_WRITE);
        CHECK(at != NONE);
    }
    harness_complete(at);
    read_superblock(h.pending[at].sqe.offset == 0 ? 0 : 1, &superblock);
    CHECK(superblock.cluster_hi == 0x77 && superblock.cluster_lo == 0x99 &&
          superblock.replica == 3);
    while (h.store->current == 0) {
        expect_completion(submit(txn_append(sequence, 4, 128)), VSR_IO_OK);
        sequence++;
        CHECK(sequence < 64);
    }
    harness_run();
    vsr_io_bump_init(&region, lease_memory, LEASE_BYTES);
    CHECK(vsr_io_codec_get_segment(
              disk_image + slot_offset(1), (size_t)h.header_bytes, &limits,
              &region, &fixed, &identity, &hard, &checkpoint) == VSR_OK);
    CHECK(identity.cluster.hi == 0x77 && identity.replica == 3);
    CHECK(hard.recovery_owed == 1 && hard.reserved == 0);
    CHECK(hard.role == VSR_MEMBER_WITNESS && hard.epoch != NULL &&
          hard.epoch->current->count == 1);
    CHECK(checkpoint != NULL && checkpoint->id.hi == 0x51 &&
          checkpoint->op == 7 && checkpoint->manifest.size == 16);
    harness_close();
}

/* An epoch record of two memberships of VSR_MAX_MEMBERS members. */
static void full_epoch(struct vsr_shape_epoch *e, uint64_t first)
{
    struct vsr_shape_membership *both[2] = {&e->current, &e->previous};

    for (uint32_t m = 0; m < 2; ++m) {
        struct vsr_shape_membership *shape = both[m];

        for (uint32_t i = 0; i < VSR_MAX_MEMBERS; ++i) {
            shape->members[i].id = first + (uint64_t)m * 100 + i;
            shape->members[i].role = VSR_MEMBER_FULL;
            shape->members[i].reserved = 0;
        }
        shape->membership.epoch = 1 - m;
        shape->membership.members = shape->members;
        shape->membership.count = VSR_MAX_MEMBERS;
        shape->membership.faults = 1;
    }
    e->epoch.current = &e->current.membership;
    e->epoch.previous = &e->previous.membership;
    e->epoch.boundary = 5;
    e->epoch.phase = VSR_EPOCH_STEADY;
    e->epoch.reserved = 0;
}

static void check_full_epoch_copy(const struct vsr_epoch *epoch, uint64_t first)
{
    CHECK(epoch != NULL && epoch->current != NULL && epoch->previous != NULL);
    for (uint32_t m = 0; m < 2; ++m) {
        const struct vsr_membership *membership =
            m == 0 ? epoch->current : epoch->previous;

        CHECK(membership->count == VSR_MAX_MEMBERS);
        for (uint32_t i = 0; i < VSR_MAX_MEMBERS; ++i) {
            CHECK(membership->members[i].id == first + (uint64_t)m * 100 + i);
        }
    }
}

/* The state copies hold the largest hard state and anchor the limits
 * allow: two memberships of VSR_MAX_MEMBERS in each epoch and a manifest
 * of manifest_bytes, as applied, and as recovered and loaded. */
static void test_full_state(void)
{
    struct config c = base_config();
    struct vsr_shape_epoch hard_epoch;
    struct vsr_shape_epoch anchor_epoch;
    struct vsr_hard_state hard = {0};
    struct vsr_checkpoint checkpoint = {{0x51, 1}, 7, 1, NULL, {NULL, 0, 0, 0}};
    struct vsr_span manifest;
    unsigned char bytes[64];
    const struct vsr_loaded *loaded = NULL;
    const struct vsr_recovered *row;
    struct txn *t;
    uint64_t op;
    uint32_t lease = NONE;

    CHECK(limits.manifest_bytes == sizeof(bytes));
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        bytes[i] = (unsigned char)(i * 5 + 1);
    }
    full_epoch(&hard_epoch, 1000);
    full_epoch(&anchor_epoch, 2000);
    hard.view = 1;
    hard.last_normal_view = 1;
    hard.epoch = &hard_epoch.epoch;
    hard.state = VSR_HARD_NORMAL;
    hard.role = VSR_MEMBER_WITNESS; /* No clients file to wait for. */
    hard.recovery_owed = 1;
    hard.committed = checkpoint.op;
    manifest.data = bytes;
    manifest.size = sizeof(bytes);
    checkpoint.epoch = &anchor_epoch.epoch;
    checkpoint.manifest.spans = &manifest;
    checkpoint.manifest.size = sizeof(bytes);
    checkpoint.manifest.count = 1;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_identity(1, VSR_MEMBER_WITNESS)), VSR_IO_OK);
    store_run(txn_append(2, 4, 8));
    store_run(txn_append(3, 4, 8)); /* Past the checkpoint's op. */
    t = txn_begin(4);
    txn_add(t, VSR_STORE_HARD_STATE, 0, 1, &hard);
    txn_add(t, VSR_STORE_PUBLISH_CHECKPOINT, 0, 1, &checkpoint);
    op = submit(txn_finish(t));
    harness_run();
    expect_completion(op, VSR_IO_OK);
    check_full_epoch_copy(h.store->hard.epoch, 1000);
    CHECK(h.store->hard.recovery_owed == 1);
    check_full_epoch_copy(h.store->anchor.epoch, 2000);
    CHECK(h.store->anchor.manifest.size == sizeof(bytes) &&
          memcmp(h.store->anchor.manifest.spans[0].data, bytes,
                 sizeof(bytes)) == 0);
    disk_crash(false);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    row = loaded->items;
    check_full_epoch_copy(h.store->hard.epoch, 1000);
    check_full_epoch_copy(h.store->anchor.epoch, 2000);
    check_full_epoch_copy(row->hard.epoch, 1000);
    CHECK(row->hard.recovery_owed == 1 && row->hard.reserved == 0);
    CHECK(row->clients_through == 0); /* A witness keeps no results. */
    CHECK(row->checkpoint != NULL && row->checkpoint->id.hi == 0x51);
    check_full_epoch_copy(row->checkpoint->epoch, 2000);
    CHECK(row->checkpoint->manifest.size == sizeof(bytes) &&
          memcmp(row->checkpoint->manifest.spans[0].data, bytes,
                 sizeof(bytes)) == 0);
    release_lease(lease);
    harness_close();
}

/* A change descriptor reaching past its record (the codec bounds neither
 * offset + length nor the descriptor area) is CORRUPT when the record is
 * read back. */
static void test_bad_descriptor(void)
{
    struct config c = base_config();
    uint64_t header_bytes;
    uint64_t max_record;
    uint64_t data;
    uint64_t sequence;
    uint64_t op;
    uint32_t lease = NONE;
    unsigned char *record;
    uint32_t length;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 64 * max_record, BLOCK);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    data = 2 * BLOCK + h.header_bytes;
    expect_completion(submit(txn_append(1, 1, 64)), VSR_IO_OK);
    harness_run();
    record = disk_image + data;
    length = vsr_io_get_u32(record + 4);
    CHECK(length == txns[1].bytes);
    /* Descriptor 0's length becomes the whole record: offset + length
     * overshoots. Both CRCs are made good again. */
    vsr_io_put_u32(record + 48 + 20, length);
    vsr_io_put_u32(record + 40, vsr_io_crc32c(0, record + 48, length - 48));
    vsr_io_put_u32(record + 44, vsr_io_crc32c(0, record, 44));
    sequence = evict_first(2);
    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_loaded(op, VSR_IO_CORRUPT, &lease);
    CHECK(h.store->state == VSR_IO_STORE_READY);
    expect_no_completion();
    harness_close();
}

/* -------------------------------------------------------------------------
 * Recovery
 * ---------------------------------------------------------------------- */

/* A configuration without holds: a submitted record is packed at once
 * (its offset known), a write covers everything packed since the last. */
static struct config plain_config(void)
{
    struct config c = base_config();

    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes += c.segment_bytes;
    return c;
}

/* Submits a transaction and drives it to completion (writes, growth or
 * a wanted base load included), then snapshots the indexes. */
static void store_run(const struct txn *t)
{
    uint64_t op = submit(t);

    harness_run();
    if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
        feed_base();
        harness_run();
    }
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->readable == t->store.sequence);
    snapshot_take();
}

/* Transaction 1 then plain appends up to `count`, each written before the
 * next, a SYNC at `sync_at` (0: none), a snapshot after each. */
static void plain_run(uint64_t count, uint64_t sync_at)
{
    for (uint64_t sequence = 1; sequence <= count; ++sequence) {
        const struct txn *t = sequence == 1 ? txn_identity(1, VSR_MEMBER_FULL)
                                            : txn_append(sequence, 2, 100);

        store_run(t);
        if (sequence == sync_at) {
            uint64_t op = submit_sync(sequence);

            harness_run();
            expect_completion(op, VSR_IO_OK);
        }
    }
}

/* Recovers after a crash that kept every block and expects `sequence`
 * with the indexes of its snapshot; the row's lease is released. */
static void expect_recovered(const struct config *c, uint64_t sequence)
{
    const struct vsr_loaded *loaded = NULL;
    uint32_t lease = NONE;
    int32_t status;

    disk_crash(false);
    harness_open_keep(c, true);
    status = harness_recover(VSR_START_RECOVER, &loaded, &lease);
    if (status != VSR_IO_OK || loaded->sequence != sequence) {
        fprintf(stderr,
                "recovered: status %d sequence %" PRIu64 ", expected %" PRIu64
                "\n",
                status, status == VSR_IO_OK ? loaded->sequence : 0, sequence);
    }
    CHECK(status == VSR_IO_OK);
    CHECK(loaded->sequence == sequence && loaded->count == 1);
    CHECK(((const struct vsr_recovered *)loaded->items)->sequence == sequence);
    release_lease(lease);
    snapshot_check(sequence);
}

/* store_run, then a SYNC and a RECLAIM of the transaction: no older
 * revision keeps anything. */
static void store_run_reclaimed(const struct txn *t)
{
    uint64_t op;

    store_run(t);
    op = submit_sync(t->store.sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_completion(submit_reclaim(t->store.sequence), VSR_IO_OK);
    CHECK(h.store->versions_count == 0 &&
          h.store->retained_begin == h.store->log_begin);
}

/* Recovery names no revision older than the record it replays, so it drops
 * what each record leaves to older ones as it goes
 * (decisions/truncate-waits-for-versions). A segment not yet freed still
 * holds truncations that add up to more than max_entries rows, or more than
 * max_entries ops long trimmed, all of them reclaimed while the store ran:
 * each log recovers, with its bounds and entries, and goes on. */
static void test_recovery_reclaims(void)
{
    for (uint32_t trims = 0; trims < 2; ++trims) {
        struct config c = plain_config();
        const struct txn *last = NULL;
        uint64_t sequence = 1;
        uint64_t begin = 1;
        uint64_t removed = 0; /* Rows, or ops, the log goes through. */

        c.max_entries = 8;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run_reclaimed(txn_identity(1, VSR_MEMBER_FULL));
        if (trims == 0) {
            store_run_reclaimed(txn_append(++sequence, 4, 8));
            while (removed <= 2 * c.max_entries) {
                removed += h.store->log_end - 3;
                last = txn_truncate(++sequence, 3, 4, 8);
                store_run_reclaimed(last);
            }
        } else {
            while (removed <= 2 * c.max_entries) {
                last = txn_append(++sequence, 4, 8);
                store_run_reclaimed(last);
                removed += 4;
                begin = h.store->log_end - 4;
                harness_capture((struct vsr_id){0x50, begin});
                store_run_reclaimed(txn_publish(
                    ++sequence, (struct vsr_id){0x50, begin}, begin - 1));
                store_run_reclaimed(txn_trim(++sequence, begin));
            }
        }
        CHECK(h.store->current == 0 && h.store->segments[0].number == 1);
        expect_recovered(&c, sequence);
        CHECK(h.store->log_begin == begin);
        CHECK(h.store->log_end == (trims == 0 ? 7 : begin + 4));
        expect_log(sequence, h.store->log_end - 4,
                   (const struct txn *const[]){last, last, last, last},
                   (const uint32_t[]){0, 1, 2, 3});
        store_run_reclaimed(txn_truncate(sequence + 1, begin + 2, 4, 8));
        harness_close();
    }
}

/* -------------------------------------------------------------------------
 * Entries stored again (decisions/uncommitted-tail-moves)
 * ---------------------------------------------------------------------- */

/* An APPEND that names `count` entries of the APPEND of `from` again, from its
 * entry `index`: the same entries, bodies included. */
static const struct txn *txn_again(uint64_t sequence, const struct txn *from,
                                   uint32_t index, uint32_t count)
{
    struct txn *t = txn_begin(sequence);

    txn_add(t, VSR_STORE_APPEND, from->entries[index].op, count,
            &from->entries[index]);
    return txn_finish(t);
}

/* A log of ops 1 to 4, two clients' entries 1 and 3 and 2 and 4, at
 * sequences 2 and 3; then hard states until another slot is the current. */
static uint64_t again_setup(const struct config *c)
{
    uint64_t sequence = 3;
    uint32_t current;

    harness_open(c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 2, 100));
    store_run(txn_append(3, 2, 100));
    current = h.store->current;
    while (h.store->current == current) {
        store_run(txn_hard(++sequence, VSR_MEMBER_FULL));
    }
    return sequence;
}

/* What an APPEND of held entries leaves as it was: the log, its end, each op's
 * client and link to the client's entry before, and each client's latest. */
struct again_index {
    uint64_t log_begin;
    uint64_t log_end;
    struct vsr_io_op_ref ops[5];
    uint64_t retained[2];
};

static struct again_index again_index(void)
{
    struct again_index x;

    memset(&x, 0, sizeof(x));
    x.log_begin = h.store->log_begin;
    x.log_end = h.store->log_end;
    for (uint64_t op = 1; op < 5; ++op) {
        x.ops[op] = *op_ref(op);
    }
    for (uint32_t i = 0; i < 2; ++i) {
        struct vsr_id client = {0x1000 + i, 1};

        x.retained[i] = client_of(client)->retained;
    }
    return x;
}

static void same_index(const struct again_index *x)
{
    CHECK(h.store->log_begin == x->log_begin && h.store->log_end == x->log_end);
    for (uint64_t op = 1; op < 5; ++op) {
        const struct vsr_io_op_ref *ref = op_ref(op);

        CHECK(ref->op == op);
        CHECK(ref->client.hi == x->ops[op].client.hi &&
              ref->client.lo == x->ops[op].client.lo);
        CHECK(ref->previous == x->ops[op].previous);
    }
    for (uint32_t i = 0; i < 2; ++i) {
        struct vsr_id client = {0x1000 + i, 1};

        CHECK(client_of(client)->retained == x->retained[i]);
    }
}

/* Ops 1 to 4 as their APPENDs stored them, at revision `sequence`, and each
 * client's latest entry; at an older revision than the last APPEND of held
 * entries, a REQUEST load is told to try again, as after a TRUNCATE. */
static void again_entries(uint64_t sequence)
{
    const bool older = sequence < h.store->reindexed;
    const struct txn *const from[] = {&txns[2], &txns[2], &txns[3], &txns[3]};
    const uint32_t index[] = {0, 1, 0, 1};
    uint64_t first = 1;

    /* A LOAD may end where the next op is in another record. */
    while (first < 5) {
        const struct vsr_loaded *loaded;
        const struct vsr_entry *entries;
        uint32_t lease = NONE;
        uint64_t op = load_log(sequence, first, 5, 4, limits.message_bytes);

        harness_run();
        loaded = expect_loaded(op, VSR_IO_OK, &lease);
        CHECK(loaded->count >= 1 && loaded->next == first + loaded->count);
        entries = loaded->items;
        for (uint32_t i = 0; i < loaded->count; ++i) {
            check_entry(&entries[i], from[first - 1 + i], index[first - 1 + i]);
        }
        first = loaded->next;
        release_lease(lease);
    }
    for (uint32_t i = 0; i < 2; ++i) {
        struct vsr_id client = {0x1000 + i, 1};
        const struct vsr_loaded *loaded;
        uint32_t lease = NONE;
        uint64_t op = load_request(sequence, client);

        harness_run();
        loaded = expect_loaded(op, older ? VSR_IO_RETRY : VSR_IO_OK, &lease);
        if (!older) {
            CHECK(loaded->count == 1);
            check_entry(loaded->items, &txns[3], i);
            release_lease(lease);
        }
    }
}

/* Held entries named again: the log, its end and the clients' index stay,
 * each op's record is the new one, and the older revision still reads them
 * where they were. */
static void test_append_again(void)
{
    const struct config c = plain_config();
    struct again_index before;
    uint64_t sequence = again_setup(&c);
    uint64_t moved;

    before = again_index();
    store_run(txn_again(moved = ++sequence, &txns[2], 1, 1));
    store_run(txn_again(++sequence, &txns[3], 0, 2));
    same_index(&before);
    CHECK(op_ref(1)->sequence == 2 && op_ref(2)->sequence == moved);
    CHECK(op_ref(3)->sequence == sequence && op_ref(4)->sequence == sequence);
    CHECK(h.store->versions_count == 3);
    again_entries(sequence);
    again_entries(moved - 1);
    harness_close();
}

/* Refused, the store failed: an APPEND that begins below log_begin, one that
 * goes past the end from inside the log, a gap, and an op of another client. */
static void test_append_again_refused(void)
{
    static struct vsr_entry entries[3];
    const struct config c = plain_config();

    for (uint32_t way = 0; way < 4; ++way) {
        uint64_t sequence = again_setup(&c);
        struct txn *t;
        uint64_t first = 0;
        uint32_t count = 0;

        store_run(txn_trim(++sequence, 2));
        entries[0] = txns[2].entries[0];
        entries[1] = txns[2].entries[1];
        entries[2] = txns[3].entries[0];
        switch (way) {
        case 0: /* Ops 1 to 3, log_begin 2. */
            first = 1;
            count = 3;
            break;
        case 1: /* Ops 3 to 5, log_end 5. */
            entries[0] = txns[3].entries[0];
            entries[1] = txns[3].entries[1];
            entries[2] = txns[3].entries[1];
            entries[2].op = 5;
            first = 3;
            count = 3;
            break;
        case 2: /* Op 6, log_end 5. */
            entries[0] = txns[3].entries[1];
            entries[0].op = 6;
            first = 6;
            count = 1;
            break;
        default: /* Op 3 of client 0x1001, which is 0x1000's. */
            entries[0] = txns[3].entries[1];
            entries[0].op = 3;
            first = 3;
            count = 1;
            break;
        }
        t = txn_begin(++sequence);
        txn_add(t, VSR_STORE_APPEND, first, count, entries);
        expect_completion(submit(txn_finish(t)), VSR_IO_CORRUPT);
        CHECK(h.store->state == VSR_IO_STORE_FAILED);
        harness_close();
    }
}

/* A crash in a move: a restart from each revision, before the first piece,
 * between them and after the last, recovers ops 1 to 4 and the clients'
 * index as they were. */
static void test_again_recovers(void)
{
    const struct config c = plain_config();

    for (uint32_t pieces = 0; pieces <= 2; ++pieces) {
        uint64_t sequence = again_setup(&c);
        struct again_index before = again_index();

        if (pieces >= 1) {
            store_run(txn_again(++sequence, &txns[2], 0, 2));
        }
        if (pieces >= 2) {
            store_run(txn_again(++sequence, &txns[3], 0, 2));
        }
        expect_recovered(&c, sequence);
        same_index(&before);
        again_entries(sequence);
        harness_close();
    }
}

/* Once the slots behind a move have freed, recovery meets ops 3 and 4 before
 * ops 1 and 2: their last records are in that order. It fills in what it
 * meets, and rebuilds the clients' index as if it had read them in order. */
static void test_again_recovers_later_first(void)
{
    struct config c = plain_config();
    struct again_index before;
    uint64_t sequence;
    uint64_t op;
    uint32_t current;

    c.segments = c.max_segments = 4;
    sequence = again_setup(&c);
    before = again_index();
    store_run(txn_again(++sequence, &txns[2], 0, 2));
    current = h.store->current;
    while (h.store->current == current) {
        store_run(txn_hard(++sequence, VSR_MEMBER_FULL));
    }
    store_run(txn_again(++sequence, &txns[3], 0, 2));
    const uint64_t later = sequence;
    store_run(txn_again(++sequence, &txns[2], 0, 2));
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    harness_run();
    /* Nothing older than ops 3 and 4 is left. */
    CHECK(vsr_io_store_free_floor(h.store) == later);
    for (uint32_t i = 0; i < h.store->slots; ++i) {
        CHECK(h.store->segments[i].phase == VSR_IO_SEGMENT_FREE ||
              h.store->segments[i].first_sequence >= later - 1);
    }
    expect_recovered(&c, sequence);
    same_index(&before);
    CHECK(op_ref(3)->sequence == later && op_ref(1)->sequence == sequence);
    again_entries(sequence);
    harness_close();
}

/* The one log set aside holds these bytes, and `log` is another one. */
static void expect_log_aside(const unsigned char *image, uint64_t size)
{
    uint32_t logs = 0;

    for (uint32_t i = 0; i < disk.files_count; ++i) {
        const struct disk_file *file = &disk.files[i];

        if (file->is_log != 0) {
            CHECK(strcmp(file->name + 3, disk.suffix) == 0);
            CHECK(file->size == size);
            CHECK(memcmp(aside_images[file->content], image, DISK_BYTES) == 0);
            logs++;
        }
    }
    CHECK(logs == 1 && disk.exists && disk.exists_media);
}

/* The suffix of the files this start set aside, as the status has it. */
static uint64_t disk_suffix(void)
{
    CHECK(disk.suffix[0] == '.');
    return strtoull(disk.suffix + 1, NULL, 16);
}

/* Starts under RECOVER on the directory as it is, record by record, to
 * READY. The load completes once, NOT_FOUND, after the directory's FSYNC that
 * follows what is set aside, and before anything is written. */
static void recover_aside(const struct config *c)
{
    struct vsr_io_completion completion;
    uint64_t op;
    uint32_t at;
    bool completed = false;

    disk_process_crash();
    disk.writes = disk.fallocates = disk.dir_flushes = 0;
    harness_open_keep(c, true);
    feed.fed = false;
    op = open_load(VSR_START_RECOVER);
    for (;;) {
        harness_poll();
        if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
            feed_base();
        }
        at = open_next();
        if (at == NONE) {
            break;
        }
        harness_complete(at);
        if (!next_completion(&completion)) {
            CHECK(completed || disk.dir_flushes == 0);
            continue;
        }
        CHECK(!completed);
        completed = true;
        CHECK(completion.op == op && completion.status == VSR_IO_NOT_FOUND);
        CHECK(disk.writes == 0 && disk.fallocates == 0);
        CHECK(disk.renames_flushed == disk.renames);
        CHECK(disk.dir_flushes == (disk.renames == 0 ? 0u : 1u));
        CHECK(!disk.exists && disk_count(file_clients) == 0);
    }
    CHECK(completed && h.store->state == VSR_IO_STORE_READY);
    disk_after_recovery();
}

/* Two clients files, and what isn't the store's to move. */
static const struct vsr_id clients_ids[2] = {
    {0x51, 1}, {UINT64_MAX, UINT64_C(0x0123456789abcdef)}};
static const char *const clients_names[2] = {
    "clients-00000000000000510000000000000001",
    "clients-ffffffffffffffff0123456789abcdef"};

/* Starts on a damaged log with two clients files, the directory and every
 * byte as they were before each start: NEW and JOIN end with `fresh`,
 * CORRUPT or, for a log they refuse before they reach the damage, REFUSED,
 * and change nothing; RECOVER sets the log aside with its clients files and
 * starts empty. The image stays, for another start. */
static void expect_damaged(const struct config *c, uint32_t damage,
                           int32_t fresh)
{
    static unsigned char image[DISK_BYTES];
    static const uint32_t modes[2] = {VSR_START_NEW, VSR_START_JOIN};
    static struct disk before;
    const struct vsr_loaded *loaded = NULL;
    struct vsr_io_store_status status;
    struct txn first = txns[1];
    struct txn *t;
    uint32_t lease = NONE;
    uint32_t reads;

    disk_crash(false);
    memcpy(image, disk_image, sizeof(image));
    CHECK(disk.files_count == 0);
    disk_add(clients_names[0], DT_REG, 1);
    disk_add(clients_names[1], DT_REG, 2);
    before = disk;
    for (uint32_t i = 0; i < 2; ++i) {
        int32_t ended;

        harness_open_keep(c, true);
        ended = harness_recover(modes[i], &loaded, &lease);
        if (ended != fresh) {
            fprintf(stderr, "damaged: status %d, expected %d\n", ended, fresh);
        }
        CHECK(ended == fresh);
        vsr_io_store_status(h.store, &status);
        CHECK(status.refused == (fresh == VSR_IO_REFUSED
                                     ? VSR_IO_STORE_REFUSED_USED
                                     : VSR_IO_STORE_NOT_REFUSED));
        CHECK(status.damaged ==
              (fresh == VSR_IO_REFUSED ? VSR_IO_STORE_NOT_DAMAGED : damage));
        CHECK(status.aside_files == 0 && status.aside[0] == 0);
        CHECK(h.store->state == VSR_IO_STORE_FAILED);
        CHECK(disk.writes == 0 && disk.fallocates == 0 && disk.renames == 0);
        CHECK(disk.exists && disk.size == before.size);
        CHECK(memcmp(disk.files, before.files, sizeof(disk.files)) == 0);
        CHECK(memcmp(disk_image, image, sizeof(image)) == 0);
        harness_close();
        disk = before;
    }
    recover_aside(c);
    vsr_io_store_status(h.store, &status);
    if (status.damaged != damage) {
        fprintf(stderr, "damaged: %u, expected %u\n", status.damaged, damage);
    }
    CHECK(status.damaged == damage && status.aside_files == 3);
    CHECK(status.aside[0] == disk_suffix() && status.aside[1] == 0);
    CHECK(status.refused == VSR_IO_STORE_NOT_REFUSED && status.error == 0);
    CHECK(status.readable == 0 && h.store->run == 1 && !h.store->identity_set);
    reads = disk.reads;
    expect_log_aside(image, before.size);
    CHECK(disk.files_count == 3 && disk_count(file_aside) == 3);
    for (uint32_t i = 0; i < 2; ++i) {
        char name[DISK_NAME];

        CHECK(snprintf(name, sizeof(name), "%s%s", clients_names[i],
                       disk.suffix) < (int)sizeof(name));
        CHECK(disk_find(name) != NULL && disk_find(name)->content == i + 1);
    }
    /* A log like any other. */
    t = txn_begin(1);
    t->identity = c->identity;
    txn_add(t, VSR_STORE_IDENTITY, 0, 1, &t->identity);
    txn_hard_state(t, VSR_MEMBER_FULL);
    expect_completion(submit(txn_finish(t)), VSR_IO_OK);
    harness_run();
    disk_crash(false);
    harness_open_keep(c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == 1 && disk_count(file_aside) == 3);
    release_lease(lease);
    txns[1] = first;
    disk = before;
    disk.files_count = 0;
    memset(disk.files, 0, sizeof(disk.files));
    disk.reads = reads;
    memcpy(disk_image, image, sizeof(image));
    memcpy(disk_flushed, image, sizeof(image));
}

/* Restarts under `c` on the image as it is and expects the refusal
 * `refused`, with nothing in the directory changed: the names, the size,
 * every byte. The image stays, for a start under the old options. */
static void expect_refused(const struct config *c, uint32_t mode,
                           uint32_t refused)
{
    static unsigned char before[DISK_BYTES];
    const struct vsr_loaded *loaded = NULL;
    struct vsr_io_store_status status;
    uint64_t size = disk.size;
    uint32_t lease = NONE;
    int32_t ended;

    memcpy(before, disk_image, sizeof(before));
    disk_crash(false);
    harness_open_keep(c, true);
    ended = harness_recover(mode, &loaded, &lease);
    vsr_io_store_status(h.store, &status);
    if (ended != VSR_IO_REFUSED || status.refused != refused) {
        fprintf(stderr,
                "refused: status %d reason %" PRIu32 ", expected %" PRIu32 "\n",
                ended, status.refused, refused);
    }
    CHECK(ended == VSR_IO_REFUSED && status.refused == refused);
    CHECK(h.store->status_changed == 1); /* A STATUS op says so. */
    CHECK(status.error == 0 && h.store->state == VSR_IO_STORE_FAILED);
    CHECK(disk.writes == 0 && disk.fallocates == 0);
    CHECK(disk.flushes == 0 && disk.dir_flushes == 0);
    CHECK(disk.exists && !disk.tmp && disk.size == size);
    CHECK(memcmp(disk_image, before, sizeof(before)) == 0);
}

/* Both CRCs of the record at `offset` made good again after an edit. */
static void image_fix_record(uint64_t offset)
{
    unsigned char *record = disk_image + offset;
    uint32_t length = vsr_io_get_u32(record + 4);

    vsr_io_put_u32(record + 40, vsr_io_crc32c(0, record + 48, length - 48));
    vsr_io_put_u32(record + 44, vsr_io_crc32c(0, record, 44));
}

/* Offsets in the format 3 HARD_STATE payload. */
enum restart_field {
    RESTART_PROMISED = 24,
    RESTART_SURVIVED = 32,
    RESTART_PARTIAL = 56,
};

/* A bad hard-state change fences a running store. The same change in a
 * checksummed record is damage, not a torn tail, even if a later record
 * would overwrite it with valid hard state. */
static void reject_restart_hard(enum restart_field field)
{
    const struct config c = plain_config();
    struct txn *t;
    unsigned char *record;
    unsigned char *at;
    uint64_t value = 0;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 2, 8));
    store_run(txn_finish(txn_restart_hard(3)));
    t = txn_restart_hard(4);
    switch (field) {
    case RESTART_PROMISED:
        value = --t->hard.promised;
        break;
    case RESTART_SURVIVED:
        value = t->hard.survived = 3; /* Exclusive log end. */
        break;
    case RESTART_PARTIAL:
        value = t->hard.partial = 2;
        break;
    }
    expect_completion(submit(txn_finish(t)), VSR_IO_CORRUPT);
    CHECK(h.store->state == VSR_IO_STORE_FAILED);
    expect_recovered(&c, 3);

    store_run(txn_finish(txn_restart_hard(4)));
    store_run(txn_finish(txn_restart_hard(5)));
    record = disk_image + txns[4].file_offset;
    CHECK(vsr_io_get_u32(record + 48) == VSR_STORE_HARD_STATE);
    at = record + vsr_io_get_u32(record + 48 + 16) + field;
    if (field == RESTART_PARTIAL) {
        vsr_io_put_u32(at, (uint32_t)value);
    } else {
        vsr_io_put_u64(at, value);
    }
    image_fix_record(txns[4].file_offset);
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

static void test_restart_promise_regression(void)
{
    reject_restart_hard(RESTART_PROMISED);
}

static void test_restart_survived_outside_log(void)
{
    reject_restart_hard(RESTART_SURVIVED);
}

static void test_restart_invalid_partial(void)
{
    reject_restart_hard(RESTART_PARTIAL);
}

/* The op of the newest completed record in the snapshot of `sequence`. */
static uint64_t newest_result(uint64_t sequence)
{
    uint64_t op = 0;

    for (uint32_t i = 0; i < snapshots[sequence].clients_count; ++i) {
        const struct snap_client *client = &snapshots[sequence].clients[i];

        op = client->op > op ? client->op : op;
    }
    return op;
}

/* Every prefix of the script: the crash after sequence n (every block
 * kept) recovers exactly n with the indexes, the state and the base of
 * its snapshot, in a superblock with run + 1 and the floor n; the script
 * then continues over the recovered log (the never-rewrite model checks
 * every write) and a second crash finds all of it. Segments seal, the
 * ring wraps, the third slot grows and slots free along the way. */
static void recover_prefixes(uint8_t sync_mode)
{
    struct config c = script_config(sync_mode);
    bool reused = false;
    bool results = false;
    uint64_t header_bytes;
    uint64_t max_record;

    /* About the smallest segment, so the script wraps the segment table. */
    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + max_record, BLOCK) + 2 * BLOCK;

    for (uint64_t n = 1; n <= SCRIPT_LENGTH; ++n) {
        const struct vsr_loaded *loaded = NULL;
        const struct vsr_recovered *row;
        struct vsr_io_wire_superblock superblock;
        struct vsr_id anchor = script_anchor(n);
        uint32_t lease = NONE;
        uint32_t run;
        uint64_t revision;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        script_run(1, n);
        run = h.store->run;
        revision = h.store->superblock_revision;
        reused = reused || h.store->next_segment > c.max_segments + 1;
        disk_crash(false);
        harness_open_keep(&c, true);
        CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
        row = loaded->items;
        CHECK(loaded->count == 1 && loaded->sequence == n);
        CHECK(row->sequence == n);
        CHECK(row->identity.cluster.hi == 0x77 && row->identity.replica == 3);
        /* The core takes an empty log at op 1 (vsr.h), which the store
         * holds as no bounds until a change names an op. */
        CHECK(row->log_begin ==
                  (snapshots[n].log_begin != 0 ? snapshots[n].log_begin : 1) &&
              row->log_end ==
                  (snapshots[n].log_end != 0 ? snapshots[n].log_end : 1));
        CHECK(row->clients_through == newest_result(n));
        results = results || row->clients_through != 0;
        CHECK(row->hard.role == VSR_MEMBER_FULL && row->hard.view == 1);
        CHECK(row->hard.epoch != NULL && row->hard.epoch->current != NULL &&
              row->hard.epoch->current->count == 1 &&
              row->hard.epoch->current->members[0].id == 1);
        if (anchor.hi == 0) {
            CHECK(row->checkpoint == NULL && !feed.fed);
        } else {
            uint64_t published = (n - 12) / 10 * 10 + 12;

            CHECK(row->checkpoint != NULL &&
                  row->checkpoint->id.hi == anchor.hi);
            CHECK(row->checkpoint->manifest.size == 16 &&
                  memcmp(row->checkpoint->manifest.spans[0].data,
                         txns[published].manifest_bytes, 16) == 0);
            CHECK(feed.fed && feed.id.hi == anchor.hi);
            CHECK(h.store->client_base_id.hi == anchor.hi);
        }
        release_lease(lease);
        snapshot_check(n);
        CHECK(h.store->run == run + 1 && h.store->durable == n);
        CHECK(h.store->written == n && h.store->flushed == n);
        CHECK(h.store->superblock_floor == n && h.store->reclaim == 0);
        CHECK(h.store->superblock_revision == revision + 1);
        read_superblock(h.store->superblock_next == 0 ? 1 : 0, &superblock);
        CHECK(superblock.run == run + 1 && superblock.durable_floor == n);
        CHECK(superblock.slots == h.store->slots &&
              superblock.revision == revision + 1);
        CHECK(superblock.cluster_hi == 0x77 && superblock.replica == 3);
        CHECK(disk.flushes == (sync_mode == VSR_IO_SYNC_FDATASYNC ? 2u : 0u));
        CHECK(h.store->head == 0 && h.store->file_head % BLOCK == 0);
        CHECK(h.store->segments[h.store->current].phase == VSR_IO_SEGMENT_OPEN);
        /* Writing resumes; the second crash finds the continuation. */
        script_run(n + 1, n + 3);
        expect_recovered(&c, n + 3);
        harness_close();
    }
    CHECK(reused && results);
}

static void test_recover_prefixes(void)
{
    recover_prefixes(VSR_IO_SYNC_FDATASYNC);
}

static void test_recover_prefixes_dsync(void)
{
    recover_prefixes(VSR_IO_SYNC_DSYNC);
}

/* The torn tail: the last write, of three records over several blocks,
 * persists only its first `tear` blocks; the records complete within
 * them are recovered, the rest is the tail, and writing resumes at the
 * block after the last valid record. Then a lost middle block with the
 * later block persisted, and the run rule: a persisted block of a torn
 * write behind a block rewritten by a later run is rejected. */
static void test_recover_torn(void)
{
    struct config c = plain_config();
    uint32_t at;
    uint64_t expected = 5;

    for (uint32_t tear = 0;; ++tear) {
        uint64_t write_offset;
        uint64_t blocks;
        uint64_t resume;

        expected = 5;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        plain_run(5, 5);
        for (uint64_t sequence = 6; sequence <= 8; ++sequence) {
            expect_completion(submit(txn_append(sequence, 3, 100)), VSR_IO_OK);
            snapshot_take();
        }
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_WRITE);
        write_offset = h.pending[at].sqe.offset;
        blocks = (h.pending[at].sqe.length + BLOCK - 1) / BLOCK;
        CHECK(write_offset == txns[6].file_offset && blocks >= 3);
        for (uint64_t sequence = 6; sequence <= 8; ++sequence) {
            if (txns[sequence].file_offset + txns[sequence].bytes <=
                write_offset + tear * BLOCK) {
                expected = sequence;
            }
        }
        disk.tear_armed = 1;
        disk.tear_blocks = tear;
        harness_complete(at); /* Lost. */
        expect_recovered(&c, expected);
        /* Records 6 to 8 carry the floor 5; none of 1 to 5 does. */
        CHECK(h.store->recovery.durable_floor == (expected > 5 ? 5u : 0u));
        resume = h.store->file_head;
        CHECK(
            resume ==
            round_up(txns[expected].file_offset + txns[expected].bytes, BLOCK));
        /* The next record goes to that block; the model would trap a
         * rewrite below it. The bytes after the last valid record in its
         * block (a torn record's head, when one straddles the tear) are
         * dead: the next recovery skips them to find that record
         * (decisions/recovery-flush-and-resume). */
        expect_completion(submit(txn_append(expected + 1, 1, 8)), VSR_IO_OK);
        harness_run();
        CHECK(txns[expected + 1].file_offset == resume);
        snapshot_take();
        expect_recovered(&c, expected + 1);
        harness_close();
        if (tear == blocks) {
            CHECK(expected == 8);
            break;
        }
        CHECK(expected < 8);
    }
    /* A lost middle block: the record straddling it ends the log, the
     * later block's records are the tail and their flushed floors count
     * (the sweep) but stay below the recovered sequence. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(5, 5);
    for (uint64_t sequence = 6; sequence <= 8; ++sequence) {
        expect_completion(submit(txn_append(sequence, 3, 100)), VSR_IO_OK);
        snapshot_take();
    }
    harness_run();
    CHECK(h.store->written == 8);
    at = (uint32_t)((txns[7].file_offset + 8) / BLOCK);
    disk_lose_block(at);
    CHECK(txns[8].file_offset >= (at + 1) * BLOCK); /* 8 survives whole. */
    for (uint64_t sequence = 5; sequence <= 8; ++sequence) {
        if (txns[sequence].file_offset + txns[sequence].bytes <= at * BLOCK) {
            expected = sequence;
        }
    }
    CHECK(expected < 8);
    expect_recovered(&c, expected);
    CHECK(h.store->recovery.durable_floor == 5); /* Record 8, swept. */
    harness_close();
    /* The run rule: record 2 (run 1) fills block b exactly, record 3
     * (run 1) starts at b + 1; block b is lost, 2' (run 2) rewrites it
     * within the block; the next recovery must not take the old 3. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(1, 1);
    expect_completion(submit(txn_truncate(2, 1, 2, 144)), VSR_IO_OK);
    CHECK(txns[2].bytes == BLOCK && txns[2].file_offset % BLOCK == 0);
    snapshot_take();
    expect_completion(submit(txn_append(3, 1, 8)), VSR_IO_OK);
    snapshot_take();
    CHECK(txns[3].file_offset == txns[2].file_offset + BLOCK);
    harness_run();
    disk_lose_block(txns[2].file_offset / BLOCK);
    expect_recovered(&c, 1);
    CHECK(h.store->file_head == txns[2].file_offset);
    expect_completion(submit(txn_append(2, 1, 8)), VSR_IO_OK);
    CHECK(txns[2].bytes < BLOCK);
    harness_run();
    snapshot_take();
    CHECK(h.store->run == 2);
    expect_recovered(&c, 2);
    CHECK(h.store->run == 3 && h.store->log_end == 2);
    harness_close();
}

/* The durable floor (decisions/durable-floor): a bad record above F is the torn
 * tail, at or below F it is damage, F being carried by a later valid
 * record's flushed alone (the superblock still says 0); a PAD whose
 * length does not reach the block's end is a bad range too. */
static void test_recover_floor(void)
{
    struct config c = plain_config();
    struct vsr_io_wire_superblock superblock;
    uint64_t pad;

    /* Record 9 damaged: above F = 6 (records 7 to 10 carry it). */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    read_superblock(0, &superblock);
    CHECK(superblock.durable_floor == 0);
    disk_image[txns[9].file_offset + 60] ^= 0xFF;
    expect_recovered(&c, 8);
    CHECK(h.store->recovery.durable_floor == 6);
    harness_close();
    /* Record 7 damaged: the first above F. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    disk_image[txns[7].file_offset + 60] ^= 0xFF;
    expect_recovered(&c, 6);
    harness_close();
    /* Record 5 damaged: at or below F, which only record 7's flushed
     * carries, found by the sweep behind the bad one. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    disk_image[txns[5].file_offset + 60] ^= 0xFF;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
    /* The floor from the superblock alone (an idle write persisted it):
     * record 6 damaged is damage even with no record after it. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(6, 6);
    h.now += 200000000;
    harness_run(); /* The idle superblock write. */
    read_superblock(h.store->superblock_next == 0 ? 1 : 0, &superblock);
    CHECK(superblock.durable_floor == 6);
    disk_image[txns[6].file_offset + 60] ^= 0xFF;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
    /* A bad PAD (its length is not CRC-covered) after record 8, or after
     * record 4 below F, is the dead tail of its block: the chain resumes
     * with record 9, or 5, at the next block
     * (decisions/recovery-flush-and-resume); the recovered log is whole. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    pad = txns[8].file_offset + txns[8].bytes;
    CHECK(pad % BLOCK != 0 &&
          vsr_io_get_u32(disk_image + pad) == VSR_IO_PAD_MAGIC);
    vsr_io_put_u32(disk_image + pad + 4, BLOCK); /* Past the block. */
    expect_recovered(&c, 10);
    CHECK(h.store->recovery.durable_floor == 6);
    harness_close();
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    pad = txns[4].file_offset + txns[4].bytes;
    CHECK(pad % BLOCK != 0);
    vsr_io_put_u32(disk_image + pad + 4, 8); /* Short of the block. */
    expect_recovered(&c, 10);
    harness_close();
    /* A bad PAD at a block boundary (the PAD of a write whose last
     * record filled its block) ends the chain there. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    vsr_io_put_u32(disk_image + txns[9].file_offset, VSR_IO_PAD_MAGIC);
    vsr_io_put_u32(disk_image + txns[9].file_offset + 4, 8);
    CHECK(txns[9].file_offset % BLOCK == 0);
    expect_recovered(&c, 8);
    harness_close();
    /* CRC-valid bytes whose content contradicts the log (an APPEND not
     * at the log end) are CORRUPT wherever they lie. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(10, 6);
    vsr_io_put_u64(disk_image + txns[9].file_offset + 48 + 8, 1000);
    image_fix_record(txns[9].file_offset);
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

/* Replicated mode: all that was packed gets on media. */
static void replicated_settle(void)
{
    if (h.options.sync_mode == VSR_IO_SYNC_FDATASYNC) {
        h.now += INTERVAL;
        harness_run();
    }
    CHECK(status_durable() == h.store->readable);
}

/* Replicated mode: records 1 to 3, the third a checkpoint, are on media, and
 * none of them says so of the third. `carried`: a fourth one does; else the
 * idle write. */
static void replicated_log(const struct config *c, bool carried)
{
    struct vsr_io_wire_superblock superblock;
    struct vsr_io_wire_record record;

    harness_open(c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 2, 100));
    harness_capture(clients_ids[0]);
    store_run(txn_publish(3, clients_ids[0], 1));
    replicated_settle();
    CHECK(h.store->superblock_floor < 3);
    if (carried) {
        store_run(txn_append(4, 2, 100));
        memcpy(&record, disk_image + txns[4].file_offset, sizeof(record));
        CHECK(record.sequence == 4 && record.flushed == 3);
        replicated_settle();
    } else {
        h.now += INTERVAL;
        harness_run();
    }
    read_superblock(h.store->superblock_next == 0 ? 1 : 0, &superblock);
    CHECK(carried ? superblock.durable_floor < 3
                  : superblock.durable_floor == 3);
    disk_crash(true); /* All this is on media. */
}

/* A damaged record in replicated mode (decisions/durable-floor), where no SYNC
 * says what is on media. At or below the floor, which a later record or the
 * idle write carries, the log is set aside with its checkpoint's clients file,
 * whether the first record is damaged or the last one the floor covers. A
 * record no floor covers is the torn tail. */
static void test_replicated_damage(void)
{
    static const uint8_t modes[2] = {VSR_IO_SYNC_FDATASYNC, VSR_IO_SYNC_DSYNC};

    for (uint32_t m = 0; m < 2; ++m) {
        struct config c = replicated_config(modes[m]);

        c.segments = c.max_segments = 8; /* No flush for want of room. */
        for (uint32_t carried = 0; carried < 2; ++carried) {
            for (uint64_t record = 1; record <= 3; record += 2) {
                replicated_log(&c, carried != 0);
                disk_image[txns[record].file_offset + 60] ^= 1;
                /* NEW and JOIN refuse a log once they found a record. */
                expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG,
                               record == 1 ? VSR_IO_CORRUPT : VSR_IO_REFUSED);
                harness_close();
            }
        }
        harness_open(&c);
        harness_start(VSR_START_NEW);
        plain_run(3, 0);
        replicated_settle();
        CHECK(h.store->superblock_floor < 3);
        disk_crash(true);
        memset(disk_image + txns[3].file_offset + txns[3].bytes / 2, 0,
               txns[3].bytes / 2);
        expect_recovered(&c, 2);
        harness_close();
    }
}

/* Stale headers (decisions/recovery-successor-rule): a successor whose records
 * were all lost is abandoned and its slot freed, writing resumes in the segment
 * holding the last record; the new segment then taking that slot loses
 * its header write while its records persist, and the old header, which
 * names the same sequence, still leads to them; a reused slot whose new
 * header is lost under an old header naming another sequence makes its
 * records the tail. */
static void test_recover_stale(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_id x = {0x51, 1};
    uint64_t sequence = 2;
    uint64_t sealed_at;
    uint64_t before;

    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes += c.segment_bytes;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(1, 1);
    while (h.store->current == 0) {
        store_run(txn_append(sequence, 2, 100));
        sequence++;
    }
    sealed_at = h.store->segments[0].last_sequence;
    CHECK(sealed_at == sequence - 2 && h.store->segments[1].number == 2);
    /* Segment 2's records lost, its header kept: abandoned. */
    for (uint64_t at = (slot_offset(1) + h.header_bytes) / BLOCK;
         at < h.store->file_head / BLOCK; ++at) {
        disk_lose_block(at);
    }
    expect_recovered(&c, sealed_at);
    CHECK(h.store->current == 0 && h.store->segments[1].number == 0);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_OPEN);
    CHECK(h.store->next_segment == 3);
    /* A record that does not fit seals segment 1 again: segment 3 takes
     * slot 1 over the abandoned header, whose write is then lost while
     * the record persists: header 2 names sealed_at too, so the record
     * is found under it. */
    store_run(txn_append(sealed_at + 1, 4, 250));
    CHECK(h.store->current == 1 && h.store->segments[1].number == 3);
    CHECK(disk.dirty[slot_offset(1) / BLOCK] != 0);
    disk_lose_block(slot_offset(1) / BLOCK);
    CHECK(vsr_io_get_u64(disk_image + slot_offset(1) + 16) == 2);
    expect_recovered(&c, sealed_at + 1);
    CHECK(h.store->segments[1].number == 2 && h.store->current == 1);
    CHECK(h.store->next_segment == 3 && h.store->segments[1].run == 1);
    /* Fill slot 1, grow into slot 2 (segment 3 again: 3 was never
     * durable), recover once more. */
    sequence = sealed_at + 2;
    while (h.store->current == 1) {
        store_run(txn_append(sequence, 2, 100));
        sequence++;
    }
    CHECK(h.store->current == 2 && h.store->segments[2].number == 3);
    store_run(txn_append(sequence, 1, 8));
    expect_recovered(&c, sequence);
    CHECK(h.store->segments[2].number == 3 && h.store->current == 2);
    sequence++;
    /* Free slot 0's segment and reuse it as segment 4: its header write
     * is lost but its records persist; the old header names sequence 0,
     * so they are the tail and the slot is free again. */
    store_run(txn_trim(sequence, h.store->log_end));
    sequence++;
    harness_capture(x); /* A base above the records frees their slots. */
    store_run(txn_publish(sequence, x, h.store->log_end - 1));
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    harness_run();
    sequence++;
    while (h.store->current == 2) {
        store_run(txn_append(sequence, 2, 100));
        sequence++;
    }
    before = h.store->segments[2].last_sequence;
    CHECK(h.store->current == 0 && h.store->segments[0].number == 4);
    CHECK(before == sequence - 2 && disk.dirty[slot_offset(0) / BLOCK] != 0);
    disk_lose_block(slot_offset(0) / BLOCK);
    CHECK(vsr_io_get_u64(disk_image + slot_offset(0) + 16) == 1);
    expect_recovered(&c, before);
    CHECK(h.store->current == 2 && h.store->segments[0].number == 0);
    CHECK(h.store->next_segment == 4);
    harness_close();
}

/* The superblocks: the newer valid copy wins, a damaged copy leaves the
 * other, both damaged is damage, and a growth whose superblock write was
 * lost is recovered from the file's size. */
static void test_recover_superblocks(void)
{
    struct config c = plain_config();
    struct vsr_io_wire_superblock superblock;
    uint64_t sequence = 2;
    const struct txn *held;

    c.segments = 2;
    c.max_segments = 3;
    harness_open(&c);
    hold_growth(&c);
    harness_start(VSR_START_NEW);
    plain_run(1, 1);
    held = fill_log(&sequence);
    allow_growth(&c);
    store_run(held);
    /* Creation wrote revision 1 to both, the identity 2 to copy 0, the
     * growth 3 to copy 1. */
    read_superblock(0, &superblock);
    CHECK(superblock.revision == 2 && superblock.slots == 2);
    read_superblock(1, &superblock);
    CHECK(superblock.revision == 3 && superblock.slots == 3);
    /* The newer copy damaged: the older, naming two slots, with a file
     * of three; the recovery rewrites the damaged copy. */
    memset(disk_image + BLOCK, 0, BLOCK);
    expect_recovered(&c, sequence - 1);
    CHECK(h.store->superblock_next == 0 && h.store->slots == 3);
    read_superblock(1, &superblock);
    CHECK(superblock.revision == 3 && superblock.slots == 3);
    /* Both valid: copy 1 wins; the recovery writes copy 0. */
    expect_recovered(&c, sequence - 1);
    CHECK(h.store->superblock_next == 1);
    read_superblock(0, &superblock);
    CHECK(superblock.revision == 4 && superblock.slots == 3);
    /* Both damaged. */
    memset(disk_image, 0, 2 * BLOCK);
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
    harness_close();
    /* A crash between the growth's FALLOCATE and its superblock. */
    harness_open(&c);
    hold_growth(&c);
    harness_start(VSR_START_NEW);
    plain_run(1, 1);
    sequence = 2;
    held = fill_log(&sequence);
    snapshot_take();
    allow_growth(&c);
    (void)submit(held);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_FALLOCATE));
    CHECK(harness_prepare() == 1);
    {
        uint32_t at = pending_of(VSR_IO_SQE_WRITE);

        CHECK(h.pending[at].sqe.offset ==
              BLOCK); /* Copy 1: the identity took 0. */
        harness_complete(at);
    }
    disk_lose_block(1);
    expect_recovered(&c, sequence - 2);
    CHECK(h.store->slots == 3 && h.store->file_size == disk.size);
    read_superblock(1, &superblock);
    CHECK(superblock.slots == 3 && superblock.revision == 3);
    /* The third slot is there: no FALLOCATE for the next segment. */
    store_run(txn_append(sequence - 1, 4, 128));
    CHECK(h.store->current == 2 && disk.fallocates == 0);
    harness_close();
}

/* Restarts and drives the recovery until the first chunk read of the
 * start segment is pending; returns its pending index. */
static uint32_t recover_until_chunk(const struct config *c, uint64_t *op)
{
    struct vsr_store_read read;

    disk_crash(false);
    harness_open_keep(c, true);
    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    *op = next_op();
    vsr_io_store_open(h.store, VSR_START_RECOVER, &h.identity, *op, &read);
    for (;;) {
        uint32_t at;

        CHECK(harness_prepare() == 1);
        at = pending_first();
        if (h.pending[at].sqe.opcode == VSR_IO_SQE_READ &&
            h.pending[at].sqe.offset == slot_offset(0) + h.header_bytes) {
            return at;
        }
        harness_complete(at);
    }
}

/* A range read again: a read error and a short read pass on the second
 * attempt, on the superblocks as on a chunk, and so does a flipped byte on
 * the one re-read of a bad range (decisions/durable-floor); a record whose header straddles a
 * chunk's end is read again from its block. */
static void test_recover_reread(void)
{
    struct config c = plain_config();
    const struct vsr_loaded *loaded = NULL;
    uint32_t lease = NONE;
    uint64_t op;
    uint64_t reads;
    uint64_t end;
    uint64_t body;
    uint64_t sequence;
    uint32_t at;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(8, 8);
    /* The superblocks: a read error, then a short read. */
    disk_crash(false);
    harness_open_keep(&c, true);
    disk.fail_read = -EIO;
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == 8);
    release_lease(lease);
    reads = disk.reads;
    disk_crash(false);
    harness_open_keep(&c, true);
    disk.short_read = BLOCK;
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == 8 && disk.reads == reads);
    release_lease(lease);
    /* A chunk: a read error, then a short read. */
    at = recover_until_chunk(&c, &op);
    CHECK(vsr_io_store_close(h.store) == VSR_EBUSY);
    disk.fail_read = -EIO;
    harness_complete(at);
    CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
    harness_run();
    expect_loaded(op, VSR_IO_OK, &lease);
    release_lease(lease);
    CHECK(h.store->readable == 8 && disk.reads == reads);
    disk_after_recovery();
    at = recover_until_chunk(&c, &op);
    disk.short_read = BLOCK;
    harness_complete(at);
    harness_run();
    expect_loaded(op, VSR_IO_OK, &lease);
    release_lease(lease);
    CHECK(h.store->readable == 8);
    disk_after_recovery();
    /* A flipped byte on the first read of record 5. */
    disk_crash(false);
    harness_open_keep(&c, true);
    disk.flip_armed = 1;
    disk.flip_offset = txns[5].file_offset + 60;
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == 8 && disk.flip_armed == 0);
    release_lease(lease);
    snapshot_check(8);
    harness_close();
    /* A record ending 40 bytes before the chunk's end (the chunk is the
     * slab, 4096 bytes from the data start): the next header is short in
     * the chunk and read again from its block. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(1, 1);
    end = slot_offset(0) + h.header_bytes + PAGE - 40;
    sequence = 2;
    for (;;) {
        uint64_t gap = end - h.store->file_head;

        /* A one-entry APPEND is 136 bytes plus its body. */
        if (gap >= 136 && gap <= 136 + 256) {
            break; /* One record of a body in range ends there. */
        }
        if (gap < 136) {
            end += PAGE; /* The next chunk's end. */
            continue;
        }
        expect_completion(submit(txn_append(sequence, 1, 200)), VSR_IO_OK);
        snapshot_take();
        sequence++;
    }
    body = end - h.store->file_head - 136;
    expect_completion(submit(txn_append(sequence, 1, (size_t)body)), VSR_IO_OK);
    snapshot_take();
    sequence++;
    CHECK(h.store->file_head == end);
    expect_completion(submit(txn_append(sequence, 2, 100)), VSR_IO_OK);
    snapshot_take();
    harness_run(); /* One write: the records lie back to back. */
    expect_recovered(&c, sequence);
    harness_close();
}

/* Start modes and the base: NEW and JOIN over an empty log proceed with
 * it, over a record they are refused; a witness loads no file; a missing
 * file is damage; a foreign RESTORE's file is wanted again at recovery;
 * an identity the superblock contradicts is damage. */
static void test_recover_modes(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_io_wire_superblock superblock;
    const struct vsr_loaded *loaded = NULL;
    const struct vsr_recovered *row;
    struct vsr_id x = {0x51, 1};
    struct vsr_id z = {0x53, 1};
    struct base_feed *file;
    uint32_t lease = NONE;

    /* An empty log under NEW, JOIN and RECOVER: NOT_FOUND, then usable. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    for (uint32_t mode = VSR_START_NEW; mode <= VSR_START_RECOVER; ++mode) {
        disk_crash(false);
        harness_open_keep(&c, true);
        CHECK(harness_recover(mode, &loaded, &lease) == VSR_IO_NOT_FOUND);
        CHECK(h.store->state == VSR_IO_STORE_READY && h.store->run == 2 + mode);
        CHECK(h.store->current == 0 && h.store->readable == 0);
    }
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    expect_recovered(&c, 1);
    /* Only the identity and the hard state: an empty log, at op 1. */
    disk_crash(false);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    row = loaded->items;
    CHECK(row->log_begin == 1 && row->log_end == 1);
    release_lease(lease);
    expect_refused(&c, VSR_START_NEW, VSR_IO_STORE_REFUSED_USED);
    expect_refused(&c, VSR_START_JOIN, VSR_IO_STORE_REFUSED_USED);
    expect_recovered(&c, 1);
    harness_close();
    /* A witness with an anchor loads no file. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_WITNESS));
    store_run(txn_publish(2, x, 1));
    store_run(txn_append(3, 2, 50));
    CHECK(h.store->client_base == 2 && h.store->client_base_id.hi == 0x51);
    expect_recovered(&c, 3);
    CHECK(!feed.fed && h.store->hard.role == VSR_MEMBER_WITNESS);
    CHECK(h.images == 0);
    CHECK(h.store->anchor.id.hi == 0x51 && h.store->client_base == 2);
    harness_close();
    /* A FULL replica whose anchor's file is missing. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    script_run(1, 14);
    feeds_reset();
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_CLIENTS, VSR_IO_REFUSED);
    harness_close();
    /* One whose application lost the anchor's image, or finds it damaged: the
     * clients file is not read. */
    for (uint32_t i = 0; i < 2; ++i) {
        harness_open(&c);
        harness_start(VSR_START_NEW);
        script_run(1, 14);
        disk.image_status = i == 0 ? VSR_IO_NOT_FOUND : VSR_IO_CORRUPT;
        expect_damaged(&c, VSR_IO_STORE_DAMAGED_IMAGE, VSR_IO_REFUSED);
        CHECK(!feed.fed);
        harness_close();
    }
    /* A foreign RESTORE: its file is wanted at the STORE and again at
     * recovery, at the RESTORE's sequence. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    script_run(1, 6);
    file = feed_of(z, true);
    file->count = 1;
    file->records[0] = txns[5].records[0];
    file->records[0].request.number = 100;
    file->records[0].op = 3;
    file->offsets[0] = 64;
    store_run(txn_restore(7, z, 2, VSR_MEMBER_FULL));
    CHECK(feed.fed && h.store->log_begin == 3 && h.store->client_base == 7);
    CHECK(client_of(txns[5].records[0].request.client)->current.number == 100);
    store_run(txn_append(8, 2, 60));
    expect_recovered(&c, 8);
    CHECK(feed.fed && feed.id.hi == 0x53 && feed.sequence == 7);
    CHECK(h.store->restored == 7 && h.store->log_begin == 3);
    harness_close();
    /* The superblock carries another identity than the log: the replica's,
     * or the options would be refused first. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    script_run(1, 4);
    read_superblock(0, &superblock);
    CHECK(superblock.replica == 3);
    superblock.replica = 4;
    vsr_io_codec_put_superblock(&superblock, disk_image, BLOCK);
    superblock.revision++;
    vsr_io_codec_put_superblock(&superblock, disk_image + BLOCK, BLOCK);
    expect_refused(&c, VSR_START_RECOVER, VSR_IO_STORE_REFUSED_REPLICA);
    c.identity.replica = 4;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

/* An APPEND at `sequence` of exactly `bytes` record bytes, found over
 * the entry count and body size. */
static const struct txn *append_of(uint64_t sequence, uint64_t bytes)
{
    for (uint32_t count = 1; count <= 4; ++count) {
        for (size_t body = 0; body <= 256; body += 8) {
            const struct txn *t = txn_append(sequence, count, body);

            if (t->bytes == bytes) {
                return t;
            }
        }
    }
    CHECK(false);
    return NULL;
}

/* The ring's wrap pads the file too: a record that fits the segment by
 * its own bytes but not with the padding of the block the wrap closes
 * seals the segment instead of overrunning it (the seal rule counts the
 * padding). The ring is a block shorter than the segment; writes bring
 * the head to a block boundary a couple of blocks before the ring's end,
 * three unwritten records bring it 200 bytes before it, and a 600-byte
 * record then needs 200 bytes of padding plus itself: 400 over the
 * segment's end. */
static void test_wrap_seal(void)
{
    struct config c = base_config();
    uint64_t ring = c.cache_bytes;
    uint64_t sequence = 1;
    uint64_t target;

    c.segment_bytes = ring + BLOCK;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    CHECK(h.store->ring_size == ring && h.store->head == h.header_bytes);
    expect_completion(submit(txn_identity(sequence++, VSR_MEMBER_FULL)),
                      VSR_IO_OK);
    harness_run();
    /* Each small record written alone pads to its block. */
    while (h.store->head < ring - 2 * BLOCK) {
        expect_completion(submit(txn_append(sequence++, 1, 8)), VSR_IO_OK);
        harness_run();
        CHECK(h.store->head % BLOCK == 0);
    }
    CHECK(h.store->head == ring - 2 * BLOCK && h.store->current == 0);
    CHECK(h.store->segments[0].used == h.store->head);
    target = ring - 200;
    while (h.store->head < target) {
        uint64_t left = target - h.store->head;
        uint64_t bytes = left > UINT64_C(384) ? 272 : left;

        expect_completion(submit(append_of(sequence++, bytes)), VSR_IO_OK);
    }
    CHECK(h.store->head == target && h.store->head % BLOCK == 312);
    CHECK(h.store->segments[0].used + 600 <= c.segment_bytes);
    expect_completion(submit(append_of(sequence++, 600)), VSR_IO_OK);
    CHECK(h.store->current == 1); /* Sealed: 200 of padding and 600. */
    CHECK(h.store->segments[0].used <= c.segment_bytes);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    CHECK(h.store->file_head <= slot_offset(1) + c.segment_bytes);
    harness_run();
    CHECK(h.store->written == sequence - 1);
    harness_close();
}

/* A record ending exactly at the ring's end needs no wrap gap, but the
 * next one goes to the ring's start: it begins a new extent, so the bytes
 * on either side of the end are two writes, each contiguous in the ring
 * (a single write from before the end read the superblock copies that
 * follow the ring into the file, or ran past the tail region). Found by a
 * random walk: a flushed record's block held a superblock image. */
static void test_wrap_exact(void)
{
    struct config c = base_config();
    uint64_t ring = c.cache_bytes;
    uint64_t sequence = 1;

    c.segment_bytes = ring + 2 * BLOCK;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(sequence++, VSR_MEMBER_FULL));
    /* Each small record written alone pads to its block. */
    while (h.store->head < ring - 2 * BLOCK) {
        store_run(txn_append(sequence++, 1, 8));
        CHECK(h.store->head % BLOCK == 0);
    }
    CHECK(h.store->head == ring - 2 * BLOCK && h.store->current == 0);
    /* Unwritten records up to the ring's end exactly, then one more. */
    while (h.store->head < ring) {
        uint64_t left = ring - h.store->head;

        expect_completion(
            submit(append_of(sequence++, left > 384 ? 272 : left)), VSR_IO_OK);
    }
    CHECK(h.store->head == ring && h.store->issued == ring - 2 * BLOCK);
    expect_completion(submit(txn_append(sequence++, 1, 8)), VSR_IO_OK);
    CHECK(h.store->head > ring && h.store->current == 0);
    harness_run(); /* The disk model checks each write's ring range. */
    CHECK(h.store->written == sequence - 1);
    snapshot_take();
    expect_recovered(&c, sequence - 1);
    harness_close();
}

/* A record of a later run behind an older run's record it does not
 * follow (decisions/log-format). Run 1 packs A at k + 1, two blocks from a
 * block boundary, and a crash tears its write after the first block, which
 * recovery's flush persists; run 2 packs A' at k + 1, of A's length and
 * bytes past the first block (only its entries' clients differ), then B'
 * at k + 2 in the second block, and a crash keeps that block but loses
 * the first: A's first block and A''s tail read as A, CRC-valid, and B'
 * (run 2, flushed k) followed it. The chain now ends at A: run 2's
 * recovery made k durable and recovered nothing after it, so a run-2
 * record behind k + 1 is not its successor. */
static void test_recover_splice(void)
{
    struct config c = plain_config();
    const struct vsr_loaded *loaded = NULL;
    const struct vsr_entry *entry;
    struct vsr_id x = {0x77, 1};
    const struct txn *t;
    uint32_t lease = NONE;
    uint64_t offset;
    uint64_t k = 4;
    uint64_t op;
    uint32_t at;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(k, k);
    t = txn_append(k + 1, 2, 256); /* Clients 0x1000 and 0x1001. */
    CHECK(t->bytes > BLOCK && t->bytes <= 2 * BLOCK);
    disk.tear_armed = 1;
    disk.tear_blocks = 1;
    expect_completion(submit(t), VSR_IO_OK);
    offset = txns[k + 1].file_offset;
    CHECK(offset % BLOCK == 0);
    harness_run(); /* The write is torn: its completion never comes. */
    expect_recovered(&c, k);
    CHECK(h.store->file_head == offset && h.store->run == 2);
    /* Run 2: A' and B' in one write over A's blocks. */
    t = txn_append_client(k + 1, 2, 256, x, 1);
    CHECK(t->bytes == txns[k + 1].bytes);
    expect_completion(submit(t), VSR_IO_OK);
    expect_completion(submit(txn_append(k + 2, 1, 8)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset == offset &&
          h.pending[at].sqe.length == 2 * BLOCK);
    harness_complete(at);
    disk_lose_block(offset / BLOCK);
    disk_crash(false);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == k + 1); /* A, not A' and B'. */
    release_lease(lease);
    op = load_log(k + 1, h.store->log_end - 2, h.store->log_end, 2,
                  limits.message_bytes);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 2);
    entry = loaded->items;
    CHECK(entry[0].request.client.hi == 0x1000 &&
          entry[1].request.client.hi == 0x1001);
    release_lease(lease);
    harness_close();
}

/* Two slots at most, and a ring so long that the store asks for no flush to
 * let it go round (decisions/tail-ring). */
static struct config freeing_config(uint8_t sync_mode)
{
    struct config c = script_config(sync_mode);

    c.segments = c.max_segments = 2;
    c.cache_bytes += 8 * c.segment_bytes;
    return c;
}

/* Records of four entries until the current slot changes: the sequence
 * that opened the new slot. */
static uint64_t fill_slot(uint64_t sequence)
{
    uint32_t current = h.store->current;

    while (h.store->current == current) {
        store_run(txn_append(sequence++, 4, 250));
    }
    return sequence - 1;
}

/* Slot 1 full: the transaction returned (at the next sequence) needs another
 * slot. Slot 0 holds sequence 1 and the records up to the one that opened
 * slot 1; a TRIM, a capture and its PUBLISH, at *published, and a SYNC put
 * every floor term above it but the RECLAIM's; the records that filled slot 1
 * after the SYNC are written, not flushed. */
static const struct txn *freeing_fill(const struct config *c,
                                      uint64_t *published)
{
    struct vsr_id x = {0x51, 1};
    const struct txn *t;
    uint64_t sequence;
    uint64_t op;

    harness_open(c);
    hold_growth(c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    sequence = fill_slot(2); /* Opened slot 1. */
    CHECK(h.store->current == 1 && h.store->segments[0].number == 1);
    store_run(txn_trim(++sequence, h.store->log_end - 1));
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    *published = sequence;
    for (;;) {
        t = txn_append(++sequence, 4, 250);
        CHECK(h.store->head % BLOCK == 0); /* No wrap padding to count. */
        if (h.store->segments[1].used + t->bytes > c->segment_bytes) {
            break;
        }
        store_run(t);
    }
    CHECK(h.store->written > h.store->flushed); /* Unflushed records. */
    return t;
}

/* freeing_fill, then its RECLAIM: slot 0 freed with the superblock write
 * naming slot 1 as the start dirty. */
static const struct txn *freeing_setup(const struct config *c)
{
    uint64_t published;
    const struct txn *t = freeing_fill(c, &published);

    expect_completion(submit_reclaim(published), VSR_IO_OK);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
    CHECK(h.store->start_slot == 1 && h.store->superblock_dirty == 1);
    return t;
}

/* Completes every pending WRITE, prepares, and again until none is. */
static void complete_writes(void)
{
    harness_prepare();
    for (uint32_t at = pending_of(VSR_IO_SQE_WRITE); at != NONE;
         at = pending_of(VSR_IO_SQE_WRITE)) {
        harness_complete(at);
        harness_prepare();
    }
}

/* A freed slot is reused only once the superblock naming the new start
 * segment is on media (decisions/freeing-floor): in FDATASYNC mode the write's
 * completion makes the slot FLUSHING, the store asks for a flush of its
 * own, and the completion of a flush issued after that makes it FREE; a
 * STORE needing the slot waits meanwhile. Variants: a crash that loses
 * the superblock's unflushed block (the older copy names segment 1 in
 * slot 0, which must still be there: reusing the slot at the write's
 * completion made this recovery a false CORRUPT); the flush freeing the
 * slot for the held STORE; a SYNC naming the held STORE's sequence (the
 * store's own flush does not wait for it: that would never end); a
 * flush issued before the write completed, which does not count. */
static void test_freeing_flush(void)
{
    struct config c = freeing_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_io_completion completion;
    const struct txn *t;
    uint64_t superblock_at;
    uint64_t store_op;
    uint64_t op;
    uint32_t at;

    /* The crash. */
    t = freeing_setup(&c);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset < 2 * BLOCK);
    superblock_at = h.pending[at].sqe.offset;
    harness_complete(at);
    (void)submit(t);
    complete_writes();
    snapshot_take();
    disk_lose_block(superblock_at / BLOCK);
    expect_recovered(&c, t->store.sequence - 1); /* Held, never packed. */
    CHECK(h.store->start_slot == 0 && h.store->segments[0].number == 1);
    harness_close();
    /* The flush frees the slot and the held STORE takes it. */
    t = freeing_setup(&c);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FLUSHING);
    store_op = submit(t);
    CHECK(h.store->stores_count == 1);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_FSYNC);
    CHECK(at != NONE);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FLUSHING);
    harness_complete(at);
    CHECK(h.store->stores_count == 0 && h.store->current == 0);
    CHECK(h.store->segments[0].number > 2 &&
          h.store->segments[0].phase == VSR_IO_SEGMENT_HEADER);
    expect_completion(store_op, VSR_IO_OK);
    harness_run();
    expect_no_completion();
    harness_close();
    /* A SYNC of the held sequence: the flush the SYNCs wait for needs
     * that STORE written, the STORE needs the slot. */
    t = freeing_setup(&c);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    store_op = submit(t);
    op = submit_sync(t->store.sequence);
    harness_run();
    expect_completion(store_op, VSR_IO_OK);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->flushed == t->store.sequence);
    harness_close();
    /* A flush in flight when the write completes was issued before it:
     * the slot waits for the next one. */
    t = freeing_setup(&c);
    op = submit_sync(t->store.sequence - 1);
    harness_poll(); /* No sync delay: the flush is due. */
    CHECK(harness_prepare() == 2);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FLUSHING);
    store_op = submit(t);
    harness_complete(pending_of(VSR_IO_SQE_FSYNC));
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FLUSHING);
    CHECK(h.store->stores_count == 1);
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_FSYNC));
    CHECK(h.store->stores_count == 0 && h.store->current == 0);
    expect_completion(store_op, VSR_IO_OK);
    harness_run();
    while (next_completion(&completion)) {
        CHECK(false);
    }
    harness_close();
}

/* Completes pending SQEs, preparing more, until only the WRITE starting
 * at file offset `lost` is left: the write a crash then loses. */
static void run_except(uint64_t lost)
{
    for (unsigned rounds = 0; rounds < 1000; ++rounds) {
        uint32_t found = NONE;

        harness_poll();
        harness_prepare();
        for (uint32_t i = 0; i < PENDING_MAX && found == NONE; ++i) {
            if (h.pending[i].state == 1 &&
                (h.pending[i].sqe.opcode != VSR_IO_SQE_WRITE ||
                 h.pending[i].sqe.offset != lost)) {
                found = i;
            }
        }
        if (found == NONE) {
            return;
        }
        harness_complete(found);
    }
    CHECK(false);
}

/* A capture before client 0xC's record: what lets media_trim cut the log
 * while that record still needs slot 0. */
static const struct vsr_id media_early = {0x52, 1};

/* Slot 0 holds sequence 1, a CLIENTS record of client 0xC at 2 and the
 * records up to the one that opened slot 1, whose sequence is returned;
 * two slots at most. */
static uint64_t media_setup(const struct config *c)
{
    struct vsr_id client = {0xC, 1};
    uint64_t number = 1;
    uint64_t op = 1;
    uint64_t sequence;

    harness_open(c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    harness_capture(media_early);
    store_run(txn_clients(2, 1, &client, &number, &op, 16));
    sequence = fill_slot(3);
    CHECK(h.store->current == 1 && h.store->segments[0].number == 1);
    return sequence;
}

/* Publishes the early capture at the log's last op and trims the log to
 * it. Returns the TRIM's sequence. */
static uint64_t media_trim(uint64_t sequence)
{
    store_run(txn_publish(sequence + 1, media_early, h.store->log_end - 1));
    store_run(txn_trim(sequence + 2, h.store->log_end - 1));
    return sequence + 2;
}

/* A crash that loses every unflushed block, then the recovery of
 * `sequence`, whose log and clients read back as before (the snapshot
 * check). */
static void crash_recover(const struct config *c, uint64_t sequence)
{
    disk_crash(true);
    expect_recovered(c, sequence);
    CHECK(h.store->reclaimed == 0 && h.store->client_base_pending == 0);
}

/* The freeing floor counts the RECLAIM revision and the client base as
 * of the sequence on media (decisions/freeing-floor): a crash can bring back
 * any revision from there on, whose row must be served whole. Each part
 * puts a change above the media with its record's write still out, lets
 * everything else complete (the superblock naming a new start segment
 * and the flush after it, when a slot was freed) and crashes, losing
 * that write: the recovered row needs slot 0, which freeing by the
 * RECLAIM or the base as they stood in memory gave up. Then the terms
 * follow a SYNC, and a STORE finding nothing to free while a term waits
 * holds and gets the flush it needs rather than failing. */
static void test_reclaim_media(void)
{
    struct vsr_id x = {0x51, 1};

    for (uint32_t mode = 0; mode < 2; ++mode) {
        struct config c = freeing_config(mode == 0 ? VSR_IO_SYNC_FDATASYNC
                                                   : VSR_IO_SYNC_DSYNC);
        const struct txn *t;
        uint64_t reclaimed;
        uint64_t retained;
        uint64_t sequence;
        uint64_t pending;
        uint64_t floor;
        uint64_t op;
        uint32_t phase;

        /* The RECLAIM term: the base covers client 0xC's record, the
         * TRIM and its RECLAIM are above the media. */
        sequence = media_setup(&c);
        harness_capture(x);
        store_run(txn_publish(++sequence, x, h.store->log_end - 1));
        op = submit_sync(sequence);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        t = txn_trim(++sequence, h.store->log_end - 1);
        expect_completion(submit(t), VSR_IO_OK); /* Packed, not written. */
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        reclaimed = h.store->reclaimed;
        retained = h.store->retained_begin;
        floor = vsr_io_store_free_floor(h.store);
        phase = h.store->segments[0].phase;
        run_except(t->file_offset);
        crash_recover(&c, sequence - 1);
        harness_close();
        /* What kept slot 0 (checked after the recovery, the verdict). */
        CHECK(reclaimed == sequence - 1 && retained == 1);
        CHECK(floor == 3 && phase == VSR_IO_SEGMENT_SEALED); /* Op 1. */
        /* The base term: the TRIM and its RECLAIM are on media, the
         * PUBLISH of a base covering client 0xC's record is not. */
        sequence = media_setup(&c);
        sequence = media_trim(sequence);
        op = submit_sync(sequence);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        CHECK(vsr_io_store_free_floor(h.store) == 2); /* Base 1 + 1. */
        harness_capture(x);
        t = txn_publish(++sequence, x, h.store->log_end - 1);
        expect_completion(submit(t), VSR_IO_OK);
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        CHECK(h.store->client_base == sequence - 1);
        pending = h.store->client_base_pending;
        floor = h.store->client_base_floor;
        phase = h.store->segments[0].phase;
        run_except(t->file_offset);
        crash_recover(&c, sequence - 1);
        harness_close();
        CHECK(pending == sequence && floor == 1);
        CHECK(phase == VSR_IO_SEGMENT_SEALED);
        /* The SYNC of the PUBLISH lets both terms through, or the flush that
         * the store asks for while it has no room (decisions/log-room). */
        sequence = media_trim(media_setup(&c));
        harness_capture(x);
        store_run(txn_publish(++sequence, x, h.store->log_end - 1));
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        op = submit_sync(sequence);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->reclaimed == sequence);
        CHECK(h.store->client_base_floor == sequence - 1 &&
              h.store->client_base_pending == 0);
        CHECK(h.store->segments[0].number == 0 &&
              h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
        harness_close();
        if (mode == 1) {
            continue;
        }
        /* Without room, and with no SYNC or STORE to come, the store flushes
         * on its own, and slot 0 is there for the next STORE. */
        sequence = media_trim(media_setup(&c));
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        harness_capture(x);
        disk.flushes = 0;
        store_run(txn_publish(++sequence, x, h.store->log_end - 1));
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        harness_run();
        CHECK(disk.flushes >= 1 && h.store->syncs_count == 0);
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
        while (h.store->current == 1) {
            op = submit(txn_append(++sequence, 4, 250));
            harness_run();
            expect_completion(op, VSR_IO_OK);
        }
        CHECK(h.store->current == 0);
        CHECK(h.store->client_base_floor == h.store->client_base);
        harness_close();
    }
}

/* A base change that waits for the media: a PUBLISH covers client 0xC's
 * record, the only CLIENTS change, but a crash can still bring back the
 * older base, which doesn't. The term compares with the base as of the
 * media, so the record's slot stays until the PUBLISH is on media; then
 * nothing is above the base and the term is gone. */
static void test_base_pending(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_id x = {0x51, 1};
    uint64_t sequence;
    uint64_t op;

    c.segments = c.max_segments = 24; /* No flush for want of room. */
    sequence = media_trim(media_setup(&c));
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    vsr_io_store_free_segments(h.store);
    CHECK(h.store->clients_sequence == 2);
    CHECK(h.store->client_base == sequence - 1 &&
          h.store->client_base_floor == 1 &&
          h.store->client_base_pending == sequence);
    CHECK(vsr_io_store_free_floor(h.store) == 2); /* Base 1 + 1. */
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->client_base_floor == sequence - 1 &&
          h.store->client_base_pending == 0);
    /* The oldest entry's record. */
    CHECK(vsr_io_store_free_floor(h.store) ==
          op_ref(h.store->log_begin)->sequence);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
    harness_close();
}

/* A client's completed record whose slot was freed under the base (the
 * base term of the floor lets it go) and reused: the ring's extents of
 * the new segment cover the old record's file range with other bytes, so
 * a CLIENT load reads the base file, and a capture copies the record from
 * it (sequence 0, the base offset). Found by a random walk: the load came
 * back CORRUPT from the new segment's bytes. */
static void test_client_freed(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_io_client_snapshot out[4];
    struct vsr_id client = {0xC, 1};
    struct vsr_id x = {0x51, 1};
    struct vsr_id none = {0, 0};
    struct vsr_io_piece piece;
    const struct vsr_client_record *record;
    const struct vsr_loaded *loaded;
    uint32_t lease = NONE;
    uint64_t base_offset;
    uint64_t sequence;
    uint64_t op;

    c.segments = c.max_segments = 2;
    sequence = media_setup(&c); /* Client 0xC's record at 2, in slot 0. */
    store_run(txn_trim(++sequence, h.store->log_end - 1));
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    base_offset = client_of(client)->base_offset;
    CHECK(base_offset != UINT64_MAX && h.store->client_base == sequence - 1);
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    harness_run();
    CHECK(h.store->segments[0].number == 0 &&
          h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
    /* Slot 0 reused past the old record's bytes, still in the ring. */
    while (h.store->current != 0 ||
           h.store->file_head < txns[2].file_offset + txns[2].bytes) {
        store_run(txn_append(++sequence, 1, 200));
    }
    CHECK(vsr_io_store_hot(h.store, txns[2].file_offset,
                           (uint32_t)txns[2].bytes, &piece));
    op = load_client(h.store->readable, client);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    record = loaded->items;
    CHECK(record->request.number == 1 && record->op == 1);
    CHECK(record->result.data.size == 16 && record->result.data.count == 1 &&
          memcmp(record->result.data.spans[0].data, txns[2].results[0], 16) ==
              0);
    release_lease(lease);
    CHECK(vsr_io_store_snapshot_clients(h.store, out, 4) == 1);
    CHECK(out[0].record.sequence == 0 && out[0].record.number == 1 &&
          out[0].record.offset == base_offset);
    CHECK(h.store->capture_floor == UINT64_MAX);
    vsr_io_store_capture_end(h.store, none, 0);
    harness_close();
}

/* A client's record newer than the base, evicted from the ring: the
 * load reads it from the log, not the base file's older record, which
 * base_offset still names (it is valid only for a record at or below the
 * base). Found by a random walk: the load returned the older record. */
static void test_client_newer(void)
{
    struct config c = base_config();
    struct vsr_id client = {0xC, 1};
    struct vsr_id x = {0x51, 1};
    const struct vsr_client_record *record;
    const struct vsr_loaded *loaded;
    struct vsr_io_piece piece;
    uint32_t lease = NONE;
    uint64_t number = 1;
    uint64_t sequence = 5;
    uint64_t op = 1;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 1, 16));
    store_run(txn_clients(3, 1, &client, &number, &op, 16));
    harness_capture(x);
    store_run(txn_publish(4, x, 1));
    CHECK(h.store->client_base == 3 &&
          client_of(client)->base_offset != UINT64_MAX);
    number = 2;
    {
        const struct vsr_id ids[1] = {client};
        const uint64_t numbers[1] = {number};
        const uint64_t ops[1] = {op};

        store_run(txn_clients(5, 1, ids, numbers, ops, 24));
    }
    while (vsr_io_store_hot(h.store, txns[5].file_offset,
                            (uint32_t)txns[5].bytes, &piece)) {
        store_run(txn_append(++sequence, 4, 200));
    }
    op = load_client(h.store->readable, client);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    record = loaded->items;
    CHECK(record->request.number == 2 && record->result.data.size == 24);
    CHECK(memcmp(record->result.data.spans[0].data, txns[5].results[0], 24) ==
          0);
    release_lease(lease);
    harness_close();
}

/* A CLIENT load of a record the base file holds, queued behind a cold
 * read, and a PUBLISH of a new capture packed meanwhile: the new file has
 * the record at another offset and base_slot names it when the load is
 * issued, so the load is resolved again then (it read the new file at
 * the old offset and completed CORRUPT; the snapshot module's open item). */
static void test_client_base_moved(void)
{
    struct config c = base_config();
    struct vsr_id ids[3] = {{0xA, 1}, {0xB, 1}, {0xC, 1}};
    struct vsr_id others[2];
    struct vsr_id x1 = {0x61, 1};
    struct vsr_id x2 = {0x62, 1};
    uint64_t numbers[3] = {1, 1, 1};
    uint64_t ops[3] = {1, 1, 1};
    const struct vsr_client_record *record;
    const struct base_feed *file;
    const struct vsr_loaded *loaded;
    struct vsr_io_piece piece;
    struct vsr_id target;
    uint32_t lease = NONE;
    uint64_t sequence = 5;
    uint64_t old_offset;
    uint64_t log_op;
    uint64_t op;
    uint32_t index = NONE;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 1, 16));
    store_run(txn_clients(3, 3, ids, numbers, ops, 16));
    harness_capture(x1);
    store_run(txn_publish(4, x1, 1));
    /* The file's last record is the target; the others grow before it. */
    file = feed_of(x1, false);
    CHECK(file != NULL && file->count == 3);
    target = file->records[2].request.client;
    old_offset = file->offsets[2];
    for (uint32_t i = 0, n = 0; i < 3; ++i) {
        if (ids[i].hi == target.hi) {
            index = i;
        } else {
            others[n++] = ids[i];
        }
    }
    CHECK(index != NONE);
    numbers[0] = 2;
    numbers[1] = 2;
    store_run(txn_clients(sequence, 2, others, numbers, ops, 64));
    while (vsr_io_store_hot(h.store, txns[3].file_offset,
                            (uint32_t)txns[3].bytes, &piece)) {
        store_run(txn_append(++sequence, 4, 200));
    }
    /* A cold LOG read in flight; the CLIENT load queues behind it. */
    log_op = load_log(h.store->readable, 1, 2, 1, limits.message_bytes);
    CHECK(harness_prepare() == 1 && pending_of(VSR_IO_SQE_READ) != NONE);
    op = load_client(h.store->readable, target);
    CHECK(h.store->loads_count == 2);
    /* The new capture and its PUBLISH move the record in the base file. */
    harness_capture(x2);
    file = feed_of(x2, false);
    CHECK(file->count == 3 && file->offsets[2] != old_offset);
    expect_completion(submit(txn_publish(++sequence, x2, 1)), VSR_IO_OK);
    harness_run();
    (void)expect_loaded(log_op, VSR_IO_OK, &lease);
    release_lease(lease);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    record = loaded->items;
    CHECK(record->request.number == 1 && record->result.data.size == 16 &&
          memcmp(record->result.data.spans[0].data, txns[3].results[index],
                 16) == 0);
    release_lease(lease);
    harness_close();
}

/* Gives the store one record of the base file being loaded. */
static int base_record_of(struct vsr_id client, uint64_t number, uint64_t op,
                          uint64_t offset)
{
    struct vsr_io_wire_client_record wire;

    memset(&wire, 0, sizeof(wire));
    wire.client_hi = client.hi;
    wire.client_lo = client.lo;
    wire.number = number;
    wire.op = op;
    return vsr_io_store_base_record(h.store, &wire, offset);
}

/* A CLIENT load of `client` at `sequence` answers with request `number`,
 * completed at `op`; 0: with no record. */
static void expect_client(uint64_t sequence, struct vsr_id client,
                          uint64_t number, uint64_t op)
{
    const struct vsr_client_record *record;
    const struct vsr_loaded *loaded;
    uint32_t lease = NONE;
    uint64_t load = load_client(sequence, client);

    harness_run();
    loaded = expect_loaded(load, VSR_IO_OK, &lease);
    CHECK(loaded->count == (number != 0 ? 1 : 0));
    if (number != 0) {
        record = loaded->items;
        CHECK(record->request.client.hi == client.hi &&
              record->request.client.lo == client.lo);
        CHECK(record->request.number == number && record->op == op);
    }
    release_lease(lease);
}

/* The hand-built restart records stand in for a member joining a later
 * history (protocol-restart.md). A base at op zero names no checkpoint. */
static struct txn *txn_rebase(uint64_t sequence, struct vsr_id id, uint64_t b)
{
    struct txn *t = txn_begin(sequence);

    if (b == 0) {
        txn_add(t, VSR_STORE_RESTORE_CHECKPOINT, 0, 0, NULL);
    } else {
        txn_checkpoint(t, id, b);
        txn_add(t, VSR_STORE_RESTORE_CHECKPOINT, 0, 1, &t->checkpoint);
    }
    txn_hard_state(t, VSR_MEMBER_FULL);
    t->hard.state = VSR_HARD_RECOVERING;
    t->hard.view = VSR_VIEW_FIRST(1);
    t->hard.committed = b;
    return t;
}

static void expect_restore_request(uint64_t sequence, struct vsr_id client,
                                   uint64_t last)
{
    uint32_t lease = NONE;
    uint64_t op = load_request(sequence, client);
    const struct vsr_loaded *loaded;

    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == (last != 0 ? 1u : 0u));
    if (last != 0) {
        check_entry(loaded->items, &txns[2], (uint32_t)last - 1);
    }
    release_lease(lease);
}

/* A late member replaces completed results, but keeps the log for comparison
 * wherever it continues the new base. The suffix entries' bodies and both
 * client indexes are checked live and after recovering the transaction. */
static void test_restore_bases(void)
{
    static const struct {
        bool trimmed;
        uint64_t base;
        uint64_t end;
        uint64_t latest_a;
        uint64_t latest_b;
    } cases[] = {
        {true, 1, 2, 0, 0},  /* Gap before retained op 3. */
        {true, 2, 5, 3, 4},  /* Exactly before it. */
        {true, 3, 5, 0, 4},  /* Base includes op 3. */
        {true, 5, 6, 0, 0},  /* Base beyond the end. */
        {true, 0, 1, 0, 0},  /* Empty base with a gap. */
        {false, 0, 5, 3, 4}, /* Empty base with a contiguous suffix. */
    };
    const struct config c = plain_config();
    const struct vsr_id a = {0x1000, 1};
    const struct vsr_id b = {0x1001, 1};
    const struct vsr_id old = {0x55, 1};
    const struct vsr_id next = {0x56, 1};
    const uint64_t old_number = 4;
    const uint64_t old_op = 4;

    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        const uint64_t base = cases[i].base;
        const uint64_t begin = base + 1;
        const uint64_t end = cases[i].end;
        /* Also cover an equal request with a different op (base 3) or
         * result bytes (base 5). Neither record can be merged with the old. */
        const uint64_t result_number = base >= 3 ? old_number : base;
        const uint64_t result_op = base >= old_op ? old_op : base;
        uint64_t sequence = 3;
        const struct vsr_loaded *loaded = NULL;
        const struct vsr_recovered *row;
        uint32_t lease = NONE;
        struct txn *t;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        store_run(txn_append(2, 4, 24));
        if (cases[i].trimmed) {
            harness_capture(old);
            store_run(txn_publish(sequence++, old, 2));
            store_run(txn_trim(sequence++, 3));
        }
        (void)txn_clients(sequence, 1, &b, &old_number, &old_op, 8);
        t = &txns[sequence++];
        txn_committed(t, old_op, VSR_MEMBER_FULL);
        store_run(txn_finish(t));
        expect_client(sequence - 1, b, old_number, old_op);

        if (base != 0) {
            struct base_feed *file = feed_of(next, true);

            (void)txn_clients(TXN_MAX - 1, 1, &b, &result_number, &result_op,
                              16);
            file->count = 1;
            file->records[0] = txns[TXN_MAX - 1].records[0];
            base_file_write(file->records, 1, file->offsets);
        }
        store_run(txn_finish(txn_rebase(sequence, next, base)));
        for (unsigned recovered = 0; recovered < 2; ++recovered) {
            CHECK(h.store->log_begin == begin && h.store->log_end == end);
            CHECK(h.store->results_through == base);
            CHECK(h.store->hard.committed == base);
            CHECK(h.store->client_base_id.hi == (base != 0 ? next.hi : 0));
            {
                const uint64_t op = load_client(sequence, b);

                harness_run();
                loaded = expect_loaded(op, VSR_IO_OK, &lease);
                CHECK(loaded->count == (base != 0 ? 1u : 0u));
                if (base != 0) {
                    const struct vsr_client_record *result = loaded->items;

                    CHECK(result->op == result_op &&
                          result->request.number == result_number);
                    CHECK(result->result.data.size == 16 &&
                          result->result.data.count == 1 &&
                          memcmp(result->result.data.spans[0].data,
                                 txns[TXN_MAX - 1].results[0], 16) == 0);
                }
                release_lease(lease);
            }
            expect_client(sequence, a, 0, 0);
            expect_restore_request(sequence, a, cases[i].latest_a);
            expect_restore_request(sequence, b, cases[i].latest_b);
            for (uint64_t p = begin; p < end; ++p) {
                uint64_t op =
                    load_log(sequence, p, p + 1, 1, limits.message_bytes);

                harness_run();
                loaded = expect_loaded(op, VSR_IO_OK, &lease);
                CHECK(loaded->count == 1);
                check_entry(loaded->items, &txns[2], (uint32_t)p - 1);
                release_lease(lease);
            }
            if (recovered == 0) {
                disk_crash(false);
                harness_open_keep(&c, true);
                CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
                      VSR_IO_OK);
                row = loaded->items;
                CHECK(row->sequence == sequence && row->log_begin == begin &&
                      row->log_end == end && row->hard.committed == base &&
                      row->clients_through == result_op);
                CHECK((row->checkpoint == NULL) == (base == 0));
                if (row->checkpoint != NULL) {
                    CHECK(row->checkpoint->id.hi == next.hi &&
                          row->checkpoint->id.lo == next.lo &&
                          row->checkpoint->op == base);
                }
                CHECK(feed.fed == (base != 0));
                if (base != 0) {
                    struct base_feed *file = feed_of(next, false);

                    CHECK(file != NULL);
                    base_file_write(file->records, file->count, file->offsets);
                }
                release_lease(lease);
            }
        }
        harness_close();
    }
}

/* The old commitment fences ordinary STOREs and same-number RESTOREs.
 * RESTORE needs exactly one HARD_STATE that commits at least its base. */
static void test_restore_guards(void)
{
    const struct config c = plain_config();
    const struct vsr_id next = {0x56, 1};

    for (unsigned fault = 0; fault < 5; ++fault) {
        struct txn *t;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        store_run(txn_append(2, 4, 24));
        t = txn_begin(3);
        txn_committed(t, 4, VSR_MEMBER_FULL);
        store_run(txn_finish(t));
        t = txn_rebase(4, next, fault == 4 ? 2 : 0);
        switch (fault) {
        case 0: /* A later restart number, but no RESTORE. */
            t->changes[0] = t->changes[1];
            t->store.count = 1;
            break;
        case 1: /* A higher view in the same restart number. */
            t->hard.last_normal_view = VSR_VIEW_FIRST(1);
            t->hard.view = t->hard.last_normal_view + 1;
            break;
        case 2: /* Only RESTORE. */
            t->store.count = 1;
            break;
        case 3: /* Neither a TRIM nor any other third change belongs here. */
            txn_add(t, VSR_STORE_TRIM, 1, 0, NULL);
            break;
        default: /* RESTORE's base must itself be committed. */
            t->hard.committed = 1;
            (void)feed_of(next, true);
            break;
        }
        {
            uint64_t op = submit(txn_finish(t));

            if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
                feed_base();
            }
            expect_completion(op, VSR_IO_CORRUPT);
        }
        CHECK(h.store->state == VSR_IO_STORE_FAILED);
        harness_close();
    }
}

/* The gap discards old ops from the new log, not older LOAD revisions.
 * Hold the RESTORE while its versions do not fit. Reusing the numbers
 * cannot make old reads see the new entries, nor can a RECLAIM of the old
 * TRIM erase new entries at those positions. */
static void test_restore_reuses_positions(void)
{
    struct config c = plain_config();
    const struct vsr_id id = {0x54, 1};
    const struct vsr_id a = {0x1000, 1};
    uint32_t lease = NONE;
    uint64_t op;
    uint64_t restore;
    struct txn *t;
    const struct vsr_loaded *loaded;

    c.max_entries = 4;
    c.segments = c.max_segments = 6;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 4, 24));
    t = txn_begin(3); /* The earlier encoding of op 1 uses a version row. */
    txn_add(t, VSR_STORE_APPEND, 1, 1, txns[2].entries);
    store_run(txn_finish(t));
    harness_capture(id);
    store_run(txn_publish(4, id, 2));
    store_run(txn_trim(5, 3));
    op = submit_sync(5);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    CHECK(vsr_io_store_entry_room(h.store) == 0);
    restore = submit(txn_finish(txn_rebase(6, id, 0)));
    expect_no_completion(); /* The ring's four rows cannot all move yet. */
    CHECK(h.store->readable == 5 && vsr_io_store_entry_room(h.store) > 0);
    expect_completion(submit_reclaim(3), VSR_IO_OK);
    expect_completion(restore, VSR_IO_OK);
    t = txn_begin(7);
    txn_entries(t, 1, 3, 32, a, 10);
    store_run(txn_finish(t));
    op = load_log(3, 1, 5, 4, limits.message_bytes);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == 5);
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&((const struct vsr_entry *)loaded->items)[i], &txns[2], i);
    }
    release_lease(lease);
    op = load_request(4, a);
    harness_run();
    (void)expect_loaded(op, VSR_IO_RETRY, &lease);

    op = submit_sync(7);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_completion(submit_reclaim(7), VSR_IO_OK);
    CHECK(h.store->versions_count == 0 && h.store->retained_begin == 1);
    op = load_log(7, 1, 4, 3, limits.message_bytes);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 3 && loaded->next == 4);
    for (uint32_t i = 0; i < 3; ++i) {
        check_entry(&((const struct vsr_entry *)loaded->items)[i], &txns[7], i);
    }
    release_lease(lease);
    expect_recovered(&c, 7);
    harness_close();
}

/* With no base file and no live ops, a following segment carries the
 * empty bounds and no anchor. Recover with either superblock while the
 * older segment is freed: both must agree with the RESTORE that is on media. */
static void test_empty_restore_superblock(void)
{
    const struct config c = plain_config();
    const struct vsr_id id = {0x54, 1};

    for (unsigned cut = 0; cut < 3; ++cut) {
        uint64_t sequence = 5;
        uint64_t op;
        uint32_t at;
        struct vsr_io_wire_segment header;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        store_run(txn_append(2, 4, 24));
        harness_capture(id);
        store_run(txn_publish(3, id, 2));
        store_run(txn_trim(4, 3));
        store_run(txn_finish(txn_rebase(sequence, id, 0)));
        CHECK(h.store->current == 0);
        while (h.store->current == 0) {
            store_run(txn_trim(++sequence, 1)); /* An empty log stays empty. */
        }
        CHECK(h.store->current == 1);
        op = submit_sync(sequence);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        read_header(1, &header);
        CHECK((header.flags & VSR_IO_SEGMENT_ANCHOR) == 0);
        CHECK(header.log_begin == 1 && header.log_end == 1 &&
              header.client_base == 5);
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_WRITE);
        CHECK(at != NONE && h.pending[at].sqe.offset < 2 * BLOCK);
        if (cut > 0) {
            harness_complete(at);
            CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FLUSHING);
        }
        if (cut > 1) {
            CHECK(harness_prepare() == 1);
            at = pending_of(VSR_IO_SQE_FSYNC);
            CHECK(at != NONE);
            harness_complete(at);
            CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
        }
        disk_crash(true);
        expect_recovered(&c, sequence);
        CHECK(h.store->start_slot == (cut < 2 ? 0u : 1u));
        CHECK(!feed.fed && h.store->base_slot == -1);
        harness_close();
    }
}

static void check_restart_hard(const struct vsr_hard_state *hard)
{
    CHECK(hard->promised == VSR_VIEW_FIRST(3) + 5);
    CHECK(hard->survived == 2 && hard->origin == 1 && hard->partial == 1);
    CHECK(hard->recovery_owed == VSR_OWED_STORE);
}

/* The restart state comes first from a retained record, then from the
 * start segment's header once that record has freed. As in test_client_freed,
 * the completed result outlives its slot through the checkpoint's clients
 * file. No retained record supplies a hard state on the second restart. */
static void test_recover_restart_hard(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    const struct vsr_id client = {0xC, 1};
    const struct vsr_id snapshot = {0x51, 1};
    const uint64_t number = 1;
    const uint64_t result_op = 1;
    const struct vsr_loaded *loaded;
    const struct vsr_recovered *row;
    struct txn *t;
    uint32_t lease = NONE;
    uint64_t sequence = 4;

    c.segments = c.max_segments = 2;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append_client(2, 1, 8, client, number));
    store_run(txn_clients(3, 1, &client, &number, &result_op, 16));
    t = txn_restart_hard(sequence);
    /* The report of op 2 fits only after this transaction's APPEND. */
    txn_entries(t, 2, 1, 8, client, number + 1);
    store_run(txn_finish(t));
    check_restart_hard(&h.store->hard);
    CHECK(h.store->start_slot == 0 && h.store->current == 0);
    disk_crash(false);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == sequence && loaded->count == 1 && !feed.fed);
    row = loaded->items;
    check_restart_hard(&row->hard);
    release_lease(lease);

    /* Fill slot 0 without changing hard state or extending the log. */
    do {
        store_run(txn_trim(++sequence, 1));
    } while (h.store->current == 0);
    CHECK(h.store->current == 1);
    store_run(txn_trim(++sequence, 3));
    harness_capture(snapshot);
    t = txn_begin(++sequence);
    txn_checkpoint(t, snapshot, 2); /* Already committed in slot 0. */
    txn_add(t, VSR_STORE_PUBLISH_CHECKPOINT, 0, 1, &t->checkpoint);
    store_run_reclaimed(txn_finish(t));
    harness_run();
    CHECK(h.store->start_slot == 1 &&
          h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
    disk_crash(true);
    memset(disk_image + slot_offset(0), 0, (size_t)c.segment_bytes);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == sequence && loaded->count == 1);
    CHECK(h.store->start_slot == 1 && feed.fed && feed.id.hi == snapshot.hi &&
          feed.id.lo == snapshot.lo);
    row = loaded->items;
    check_restart_hard(&row->hard);
    CHECK(row->log_begin == 3 && row->log_end == 3 &&
          row->clients_through == result_op);
    release_lease(lease);
    CHECK(client_of(client)->current.sequence == 0);
    /* The snapshot module would also register the recovered base file. */
    disk.base_slot = BASE_SLOT;
    h.store->base_slot = BASE_SLOT;
    expect_client(sequence, client, number, result_op);

    /* A structurally valid but semantically invalid start header is damage,
     * like a bad hard state in a retained record, not an I/O failure. */
    const uint64_t start_offset = slot_offset(1);
    const size_t header_bytes = (size_t)h.header_bytes;
    disk_crash(true);
    unsigned char *header = disk_image + start_offset;
    const uint32_t length = vsr_io_get_u32(header + 24);
    CHECK(length > 172 && length <= header_bytes);
    vsr_io_put_u32(header + 80 + 32 + RESTART_PARTIAL, 2);
    vsr_io_put_u32(header + length - 4, vsr_io_crc32c(0, header, length - 4));
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
          VSR_IO_NOT_FOUND);
    struct vsr_io_store_status status;
    vsr_io_store_status(h.store, &status);
    CHECK(status.damaged == VSR_IO_STORE_DAMAGED_LOG &&
          status.aside_files != 0);
    harness_close();
}

/* A base file's records wait in the client table until the transaction
 * held for the file packs: a CLIENT load meanwhile is answered from the
 * log alone (it found the file's record, which no base file of the store
 * held yet, and completed CORRUPT), and the entry of a client only the file
 * holds takes its place at once. A second base_begin drops what the first load
 * gave. Then a PUBLISH whose own CLIENTS change passes the
 * file's record: the file does not cover that client. */
static void test_base_staged(void)
{
    struct config c = base_config();
    struct vsr_id a = {0xA, 1}; /* The log's record 1, the file's 5. */
    struct vsr_id b = {0xB, 1}; /* Only the file holds it. */
    struct vsr_id n = {
        0xC, 1}; /* Its entry is in the log, its record in the file. */
    struct vsr_id d = {0xD, 1}; /* Only an abandoned load held it. */
    struct vsr_id z = {0x53, 1};
    struct vsr_id y = {0x52, 1};
    const struct vsr_id ids[3] = {a, b, n};
    const uint64_t numbers[3] = {5, 4, 6};
    const uint64_t ops[3] = {3, 2, 4};
    uint64_t number = 1;
    uint64_t log_op = 1;
    uint64_t offsets[3] = {0, 0, 0};
    struct vsr_client_record records[3];
    uint32_t lease = NONE;
    struct txn *t;
    uint64_t op;

    c.max_clients = 3;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    (void)txn_clients(2, 1, &a, &number, &log_op, 8);
    t = &txns[2];
    txn_entries(t, 1, 1, 8, n, 6);
    store_run(txn_finish(t));
    /* The file's records, composed in an unused transaction. */
    (void)txn_clients(TXN_MAX - 1, 3, ids, numbers, ops, 24);
    memcpy(records, txns[TXN_MAX - 1].records, sizeof(records));
    base_file_write(records, 3, offsets);
    op = submit(txn_restore(3, z, 4, VSR_MEMBER_FULL));
    CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
    vsr_io_store_base_begin(h.store);
    CHECK(base_record_of(d, 9, 4, 64) == VSR_OK);
    CHECK(client_of(d) != NULL && h.store->clients_count == 3);
    for (uint64_t i = 0; i < 3; ++i) { /* Two histories of three clients. */
        struct vsr_id more = {0xE, i + 1};

        CHECK(base_record_of(more, 1, 1, 64) == VSR_OK);
    }
    CHECK(base_record_of(b, 4, 2, 64) == VSR_ELIMIT);
    vsr_io_store_base_begin(h.store);
    CHECK(client_of(d) == NULL && h.store->clients_count == 2);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(base_record_of(ids[i], numbers[i], ops[i], offsets[i]) == VSR_OK);
    }
    /* The file's own records are compared with the staged ones. */
    CHECK(base_record_of(a, 4, 2, 64) == VSR_OK);
    CHECK(base_record_of(a, 5, 2, 64) == VSR_EINVAL);
    expect_client(2, a, 1, 1);
    expect_client(2, b, 0, 0);
    CHECK(client_of(n)->retained == 1 && client_of(n)->current.number == 0);
    CHECK(h.store->clients_count == 3);
    vsr_io_store_base_end(h.store, z, 3);
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
    expect_completion(op, VSR_IO_OK);
    for (uint32_t i = 0; i < 3; ++i) {
        expect_client(3, ids[i], numbers[i], ops[i]);
        op = load_client(2, ids[i]);
        (void)expect_loaded(op, VSR_IO_RETRY, &lease);
    }
    CHECK(client_of(n)->retained == 0 && h.store->client_base == 3);
    /* The held transaction itself completes a's request 7, past the
     * file's 6: the file covers only the two others. */
    number = 7;
    log_op = 4;
    (void)txn_clients(4, 1, &a, &number, &log_op, 8);
    t = &txns[4];
    txn_checkpoint(t, y, 4);
    txn_add(t, VSR_STORE_PUBLISH_CHECKPOINT, 0, 1, &t->checkpoint);
    op = submit(txn_finish(t));
    CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
    vsr_io_store_base_begin(h.store);
    CHECK(base_record_of(a, 6, 4, 64) == VSR_OK);
    CHECK(base_record_of(b, 4, 2, offsets[1]) == VSR_OK);
    CHECK(base_record_of(n, 6, 4, offsets[2]) == VSR_OK);
    vsr_io_store_base_end(h.store, y, 4);
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
    expect_completion(op, VSR_IO_OK);
    CHECK(client_of(a)->current.number == 7 &&
          client_of(a)->base_offset == UINT64_MAX);
    CHECK(client_of(b)->base_offset == offsets[1]);
    CHECK(h.store->client_base == 3);
    expect_client(4, a, 7, 4);
    expect_no_completion();
    harness_close();
}

/* A RESTORE whose file brings max_clients clients, over a log whose entries
 * name as many others: both have a place until the old suffix is cut, and the
 * room for new clients follows (decisions/core-admits-clients). A recovery of
 * that log takes them all again. */
static void test_restore_two_histories(void)
{
    struct config c = base_config();
    struct vsr_client_record records[4];
    struct vsr_id z = {0x53, 1};
    struct vsr_id ids[4];
    uint64_t numbers[4];
    uint64_t ops[4];
    uint64_t offsets[4];
    uint64_t room = 0;
    struct txn *t;
    uint64_t op;

    c.max_clients = 4;
    harness_open(&c);
    CHECK(!vsr_io_store_client_room(h.store, &room));
    harness_start(VSR_START_NEW);
    CHECK(vsr_io_store_client_room(h.store, &room) && room == 4);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    /* Ops 1 to 3 without a client of their own, then four that stay. */
    expect_completion(
        submit(txn_append_client(2, 3, 8, (struct vsr_id){0xA, 1}, 1)),
        VSR_IO_OK);
    for (uint32_t i = 0; i < 4; ++i) {
        expect_completion(submit(txn_append_client(
                              3 + i, 1, 8, (struct vsr_id){0xA, i + 1}, 9)),
                          VSR_IO_OK);
        harness_run();
        ids[i] = (struct vsr_id){0xB, i + 1};
        numbers[i] = 1;
        ops[i] = i < 3 ? i + 1 : 3;
    }
    CHECK(vsr_io_store_client_room(h.store, &room) && room == 0);
    (void)txn_clients(TXN_MAX - 1, 4, ids, numbers, ops, 8);
    memcpy(records, txns[TXN_MAX - 1].records, sizeof(records));
    base_file_write(records, 4, offsets);
    op = submit(txn_restore(7, z, 3, VSR_MEMBER_FULL));
    vsr_io_store_base_begin(h.store);
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(base_record_of(ids[i], numbers[i], ops[i], offsets[i]) == VSR_OK);
    }
    vsr_io_store_base_end(h.store, z, 7);
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->clients_count == 8 && h.store->clients_completed == 4);
    CHECK(vsr_io_store_client_room(h.store, &room) && room == 0);
    /* The suffix goes: a held STORE with entries gives no number, since the
     * core counts their clients itself. */
    (void)txn_truncate(8, 4, 1, 8);
    t = &txns[8];
    t->entries[0].request.client = ids[0];
    t->entries[0].request.number = 2;
    expect_completion(submit(txn_finish(t)), VSR_IO_OK);
    CHECK(h.store->clients_count == 4);
    CHECK(vsr_io_store_client_room(h.store, &room) && room == 0);
    expect_no_completion();
    harness_close();
}

/* -------------------------------------------------------------------------
 * An independent reading of the image
 *
 * What the format promises recovery finds, computed from the raw bytes by
 * the rules of docs/design/io/store-format.md
 * (decisions/recovery-successor-rule and decisions/durable-floor) and nothing
 * of the store's scanner: the random walk and the recovery fuzzer compare the
 * store's verdict with it.
 * ---------------------------------------------------------------------- */

#define CHECKED_SLOTS 8u
#define CHECKED_OPS 4096u /* Ops the checker tracks: the walk's. */

struct checked_header {
    bool valid;
    bool visited;
    uint32_t run;
    uint32_t flags;
    uint64_t number;
    uint64_t last_sequence;
    uint64_t floor;
};

struct checked {
    int32_t status; /* OK or NOT_FOUND... */
    bool damaged;   /* ...the second also for a log to be set aside. */
    uint64_t sequence;
    uint64_t floor;
    uint64_t resume;         /* File offset where writing resumes. */
    uint32_t run;            /* Of the chain so far. */
    uint32_t record_run;     /* Of its last record (the start header's). */
    uint32_t superblock_run; /* The superblock's. */
    uint32_t last_slot;      /* Slot of the last valid record, else the
                                start's. */
    uint32_t start_slot;
    uint32_t slots;
    uint64_t start_segment;
    uint64_t number[CHECKED_SLOTS]; /* Live segment by slot; 0 when free. */
    uint64_t log_begin; /* The log: the start header's, then as the chain's */
    uint64_t log_end;   /* APPEND, TRUNCATE and TRIM changes move it. */
    uint8_t appended[CHECKED_OPS]; /* Op appended by a replayed record. */
    bool identity;
    bool hard;
};

/* Bytes after a superblock's or a header's CRC (a superblock's reserved
 * field included) are zero, or the block is not valid. */
static bool checked_zero(const unsigned char *bytes, uint64_t size)
{
    for (uint64_t i = 0; i < size; ++i) {
        if (bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

/* The valid superblock copy with the greater revision, or NULL. */
static const unsigned char *checked_superblock(void)
{
    const unsigned char *best = NULL;
    uint64_t revision = 0;

    for (uint32_t copy = 0; copy < 2; ++copy) {
        const unsigned char *b = disk_image + copy * BLOCK;

        if (vsr_io_get_u32(b) != VSR_IO_SUPERBLOCK_MAGIC ||
            vsr_io_get_u32(b + 4) != VSR_IO_STORE_FORMAT ||
            vsr_io_get_u32(b + 96) != vsr_io_crc32c(0, b, 96) ||
            !checked_zero(b + 100, BLOCK - 100)) {
            continue;
        }
        if (best == NULL || vsr_io_get_u64(b + 16) > revision) {
            best = b;
            revision = vsr_io_get_u64(b + 16);
        }
    }
    return best;
}

/* The header of `slot` when valid: magic, format, generation, a length within
 * the header blocks and the CRC before it (docs/design/io/store-format.md,
 * "Segment header"). */
static void checked_header(uint32_t slot, uint64_t generation,
                           struct checked_header *out)
{
    const unsigned char *b = disk_image + slot_offset(slot);
    uint32_t length = vsr_io_get_u32(b + 24);

    memset(out, 0, sizeof(*out));
    if (vsr_io_get_u32(b) != VSR_IO_SEGMENT_MAGIC ||
        vsr_io_get_u32(b + 4) != VSR_IO_STORE_FORMAT ||
        vsr_io_get_u64(b + 8) != generation || length < 84 ||
        length > h.header_bytes ||
        vsr_io_get_u32(b + length - 4) != vsr_io_crc32c(0, b, length - 4) ||
        !checked_zero(b + length, h.header_bytes - length)) {
        return;
    }
    out->valid = true;
    out->number = vsr_io_get_u64(b + 16);
    out->flags = vsr_io_get_u32(b + 28);
    out->run = vsr_io_get_u32(b + 32);
    out->last_sequence = vsr_io_get_u64(b + 40);
    out->floor = vsr_io_get_u64(b + 48);
}

/* The length of a CRC-valid record of `generation` at `at` with `left` bytes
 * to the segment's end (docs/design/io/store-format.md, "Record"), or 0. */
static uint32_t checked_record(const unsigned char *at, uint64_t left,
                               uint64_t generation)
{
    uint32_t length;
    uint32_t count;

    if (left < 48 || vsr_io_get_u32(at) != VSR_IO_RECORD_MAGIC) {
        return 0;
    }
    length = vsr_io_get_u32(at + 4);
    if (length < 48 || length % 8 != 0 || length > left ||
        length > h.max_record ||
        vsr_io_get_u32(at + 44) != vsr_io_crc32c(0, at, 44) ||
        vsr_io_get_u64(at + 16) != generation) {
        return 0;
    }
    count = vsr_io_get_u32(at + 32);
    if (count == 0 || count > VSR_MAX_STORE_CHANGES ||
        48 + 24 * (uint64_t)count > length ||
        vsr_io_get_u32(at + 40) != vsr_io_crc32c(0, at + 48, length - 48)) {
        return 0;
    }
    return length;
}

/* Floors from the records starting in [from, limit) of a slot's data
 * that ends at `end`: every aligned position is tried, a PAD running to
 * its block's end is skipped (decisions/durable-floor). */
static void checked_sweep(const unsigned char *data, uint64_t from,
                          uint64_t limit, uint64_t end, uint64_t generation,
                          uint64_t *floor)
{
    uint64_t at = from;

    while (at + 8 <= limit) {
        uint32_t length;
        uint64_t flushed;

        if (vsr_io_get_u32(data + at) == VSR_IO_PAD_MAGIC &&
            vsr_io_get_u32(data + at + 4) == BLOCK - at % BLOCK) {
            at += BLOCK - at % BLOCK;
            continue;
        }
        length = checked_record(data + at, end - at, generation);
        if (length == 0) {
            at += 8;
            continue;
        }
        flushed = vsr_io_get_u64(data + at + 24);
        if (flushed > *floor) {
            *floor = flushed;
        }
        at += length;
    }
}

/* A replayed change as the log sees it (docs/design/io/store.md, "Indexes"):
 * an APPEND at the log's end, a TRUNCATE dropping the ops from `first`, a TRIM
 * moving the begin (an empty log starts at the first op either names);
 * IDENTITY and HARD_STATE are the state a log with records needs. The walk
 * never RESTOREs, whose begin is in its payload. */
static void checked_change(struct checked *c, uint32_t type, uint32_t count,
                           uint64_t first)
{
    if ((type == VSR_STORE_APPEND || type == VSR_STORE_TRIM) &&
        c->log_begin == 0 && c->log_end == 0) {
        c->log_begin = first;
        c->log_end = first;
    }
    switch (type) {
    case VSR_STORE_APPEND:
        for (uint64_t op = first; op < first + count; ++op) {
            CHECK(op < CHECKED_OPS);
            c->appended[op] = 1;
        }
        if (first + count > c->log_end) {
            c->log_end = first + count;
        }
        break;
    case VSR_STORE_TRUNCATE:
        for (uint64_t op = first; op < c->log_end && op < CHECKED_OPS; ++op) {
            c->appended[op] = 0;
        }
        if (first < c->log_end) {
            c->log_end = first;
        }
        break;
    case VSR_STORE_TRIM:
        first = first < c->log_end ? first : c->log_end;
        if (first > c->log_begin) {
            c->log_begin = first;
        }
        break;
    case VSR_STORE_IDENTITY:
        c->identity = true;
        break;
    case VSR_STORE_HARD_STATE:
        c->hard = true;
        break;
    default:
        break;
    }
}

/* The chain through the data of `slot` (docs/design/io/store-format.md,
 * "Recovery", step 5): a PAD to its block's end skips, a valid record
 * continues when it is the next sequence with a run not below the last one;
 * anything else inside a block is the dead tail of the last valid record's
 * block, swept for floors and skipped (decisions/recovery-flush-and-resume),
 * at a block boundary it ends the chain; the rest of the slot is swept for
 * floors. */
static void checked_scan(struct checked *c, uint32_t slot, uint64_t generation)
{
    const unsigned char *data = disk_image + slot_offset(slot);
    uint64_t end = h.options.segment_bytes;
    uint64_t at = h.header_bytes;

    while (at < end) {
        uint64_t block_left = BLOCK - at % BLOCK;
        uint64_t sequence;
        uint64_t flushed;
        uint32_t length;
        uint32_t count;
        uint32_t run;
        bool next;

        if (vsr_io_get_u32(data + at) == VSR_IO_PAD_MAGIC &&
            vsr_io_get_u32(data + at + 4) == block_left) {
            at += block_left;
            continue;
        }
        length = checked_record(data + at, end - at, generation);
        sequence = length != 0 ? vsr_io_get_u64(data + at + 8) : 0;
        run = length != 0 ? vsr_io_get_u32(data + at + 36) : 0;
        flushed = length != 0 ? vsr_io_get_u64(data + at + 24) : 0;
        /* The next sequence, a run not below the chain's, and a later
         * run's record carrying its predecessor as flushed
         * (decisions/log-format). */
        next = length != 0 && sequence == c->sequence + 1 && run >= c->run &&
               (run <= c->record_run || flushed >= c->sequence);
        if (!next) {
            if (block_left == BLOCK) {
                break;
            }
            checked_sweep(data, at, at + block_left, end, generation,
                          &c->floor);
            at += block_left;
            continue;
        }
        count = vsr_io_get_u32(data + at + 32);
        if (flushed > c->floor) {
            c->floor = flushed;
        }
        c->sequence = sequence;
        c->run = run;
        c->record_run = run;
        c->last_slot = slot;
        c->resume = slot_offset(slot) + round_up(at + length, BLOCK);
        for (uint32_t i = 0; i < count; ++i) {
            const unsigned char *change = data + at + 48 + 24 * (uint64_t)i;

            checked_change(c, vsr_io_get_u32(change),
                           vsr_io_get_u32(change + 4),
                           vsr_io_get_u64(change + 8));
        }
        at += length;
    }
    checked_sweep(data, at, end, end, generation, &c->floor);
}

/* The image as the checker reads it, on stderr (the walk's trace): the
 * superblocks, each slot's header and every CRC-valid record or PAD at an
 * aligned position of its data. */
static void checked_dump(void)
{
    const unsigned char *sb = checked_superblock();
    uint64_t generation = sb != NULL ? vsr_io_get_u64(sb + 8) : 0;
    uint64_t slots = disk.size > 2 * BLOCK
                         ? (disk.size - 2 * BLOCK) / h.options.segment_bytes
                         : 0;

    for (uint32_t copy = 0; copy < 2; ++copy) {
        const unsigned char *b = disk_image + copy * BLOCK;

        fprintf(stderr,
                "image: superblock %u: revision %" PRIu64 " start %" PRIu64
                "/%u run %u floor %" PRIu64 "%s\n",
                copy, vsr_io_get_u64(b + 16), vsr_io_get_u64(b + 72),
                vsr_io_get_u32(b + 80), vsr_io_get_u32(b + 84),
                vsr_io_get_u64(b + 88), b == sb ? " (chosen)" : "");
    }
    for (uint32_t slot = 0; slot < slots && slot < CHECKED_SLOTS; ++slot) {
        const unsigned char *data = disk_image + slot_offset(slot);
        struct checked_header header;

        checked_header(slot, generation, &header);
        fprintf(stderr,
                "image: slot %u: header %s segment %" PRIu64 " last %" PRIu64
                " run %u floor %" PRIu64 "\n",
                slot, header.valid ? "valid" : "invalid", header.number,
                header.last_sequence, header.run, header.floor);
        for (uint64_t at = h.header_bytes; at + 8 <= h.options.segment_bytes;
             at += 8) {
            uint32_t length = checked_record(
                data + at, h.options.segment_bytes - at, generation);

            if (length != 0) {
                fprintf(stderr,
                        "image:   %" PRIu64 ": record %" PRIu64 " run %u "
                        "flushed %" PRIu64 " length %u\n",
                        at, vsr_io_get_u64(data + at + 8),
                        vsr_io_get_u32(data + at + 36),
                        vsr_io_get_u64(data + at + 24), length);
            } else if (vsr_io_get_u32(data + at) == VSR_IO_PAD_MAGIC) {
                fprintf(stderr, "image:   %" PRIu64 ": pad %u\n", at,
                        vsr_io_get_u32(data + at + 4));
            }
        }
    }
}

/* The verdict on the image as it is now, under the harness
 * configuration: NOT_FOUND with `damaged` set for one that RECOVER sets
 * aside. */
static void checked_image(struct checked *c)
{
    struct checked_header headers[CHECKED_SLOTS];
    const unsigned char *sb = checked_superblock();
    uint64_t generation;
    uint32_t slot;

    memset(c, 0, sizeof(*c));
    memset(headers, 0, sizeof(headers));
    c->status = VSR_IO_NOT_FOUND;
    c->damaged = true;
    if (sb == NULL) {
        return;
    }
    generation = vsr_io_get_u64(sb + 8);
    if (vsr_io_get_u32(sb + 52) != BLOCK ||
        vsr_io_get_u64(sb + 56) != h.options.segment_bytes ||
        vsr_io_get_u32(sb + 64) != h.header_bytes / BLOCK) {
        return;
    }
    CHECK(disk.size >= 2 * BLOCK);
    c->slots = (uint32_t)((disk.size - 2 * BLOCK) / h.options.segment_bytes);
    if (c->slots < vsr_io_get_u32(sb + 68)) {
        return;
    }
    CHECK(c->slots <= CHECKED_SLOTS && c->slots <= h.options.max_segments);
    c->superblock_run = vsr_io_get_u32(sb + 84);
    c->floor = vsr_io_get_u64(sb + 88);
    c->start_segment = vsr_io_get_u64(sb + 72);
    c->start_slot = vsr_io_get_u32(sb + 80);
    for (slot = 0; slot < c->slots; ++slot) {
        checked_header(slot, generation, &headers[slot]);
        if (headers[slot].valid && headers[slot].floor > c->floor) {
            c->floor = headers[slot].floor;
        }
    }
    slot = c->start_slot;
    if (slot >= c->slots || !headers[slot].valid ||
        headers[slot].number != c->start_segment) {
        return;
    }
    headers[slot].visited = true;
    c->sequence = headers[slot].last_sequence;
    c->run = headers[slot].run;
    c->record_run = headers[slot].run;
    c->identity = (headers[slot].flags & VSR_IO_SEGMENT_STATE) != 0;
    c->hard = c->identity;
    c->log_begin = vsr_io_get_u64(disk_image + slot_offset(slot) + 64);
    c->log_end = vsr_io_get_u64(disk_image + slot_offset(slot) + 72);
    c->last_slot = slot;
    c->resume = slot_offset(slot) + h.header_bytes;
    for (;;) {
        uint32_t best = NONE;

        checked_scan(c, slot, generation);
        for (uint32_t s = 0; s < c->slots; ++s) {
            const struct checked_header *header = &headers[s];

            if (header->valid && !header->visited &&
                header->last_sequence == c->sequence && header->run >= c->run &&
                (best == NONE || header->number > headers[best].number)) {
                best = s;
            }
        }
        if (best == NONE) {
            break;
        }
        slot = best;
        headers[slot].visited = true;
        if (headers[slot].run > c->run) {
            c->run = headers[slot].run;
        }
    }
    for (uint32_t s = 0; s < c->slots; ++s) {
        if (!headers[s].visited) {
            checked_sweep(disk_image + slot_offset(s), h.header_bytes,
                          h.options.segment_bytes, h.options.segment_bytes,
                          generation, &c->floor);
        }
    }
    if (c->sequence < c->floor) {
        return;
    }
    if (c->sequence > 0 && !(c->identity && c->hard)) {
        return;
    }
    /* Every op of the recovered log was replayed (decisions/durable-floor). */
    for (uint64_t op = c->log_begin; op < c->log_end; ++op) {
        if (op >= CHECKED_OPS || c->appended[op] == 0) {
            return;
        }
    }
    for (uint32_t s = 0; s < c->slots; ++s) {
        /* Visited and not an abandoned successor. */
        if (headers[s].visited &&
            (s == c->last_slot || headers[s].last_sequence < c->sequence)) {
            c->number[s] = headers[s].number;
        }
    }
    c->damaged = false;
    c->status = c->sequence == 0 ? VSR_IO_NOT_FOUND : VSR_IO_OK;
}

/* -------------------------------------------------------------------------
 * Random walk
 *
 * A byte stream drives STOREs of every kind, SYNCs (in replicated mode, which
 * has none, the flush interval passes instead), RECLAIMs, LOADs (hot
 * and cold), admissions and replies, idle time, and crashes with a torn
 * write, lost unflushed blocks or flipped bytes, each followed by a
 * recovery, against a model of the log and the clients' records built
 * from the transaction table: what was acknowledged durable is recovered
 * (unless bytes were flipped), the recovered verdict is the checker's,
 * the recovered indexes are the pre-crash snapshot's and the segment
 * table the checker's, everything the model holds reads back identically
 * after every recovery and along the way, and the disk model's
 * never-rewrite bits hold across crashes. The unit test drives it from a
 * seeded generator, the recovery fuzzer from its input.
 * ---------------------------------------------------------------------- */

#define WALK_CLIENTS 3u
#define WALK_OPS 4096u
#define WALK_MAX_LOG 200u
#define WALK_BYTES 4096u
#define WALK_EXPECTED 64u

enum walk_kind { WALK_STORE, WALK_SYNC, WALK_RECLAIM };

struct walk_entry {
    uint64_t sequence; /* Transaction that appended the op; 0 none. */
    uint32_t index;
};

struct walk_client {
    uint64_t sequence; /* Latest CLIENTS record: transaction, index. */
    uint64_t number;
    uint64_t op;
    uint32_t index;
};

struct walk_stats {
    uint64_t steps;
    uint64_t stores;
    uint64_t held;
    uint64_t syncs;
    uint64_t reclaims;
    uint64_t loads;
    uint64_t cold;
    uint64_t captures;
    uint64_t crashes;
    uint64_t torn;
    uint64_t lost;
    uint64_t flips;
    uint64_t recovered;
    uint64_t not_found;
    uint64_t aside; /* Damaged logs set aside. */
};

struct walk {
    struct config c;
    const uint8_t *bytes;
    size_t size;
    size_t at;
    uint64_t sequence;    /* Last submitted (or recovered) transaction. */
    uint64_t durable_ack; /* Greatest sequence acknowledged durable. */
    uint32_t captures;
    bool trace;      /* VSR_WALK_TRACE set: every step on stderr. */
    bool corrupting; /* Bytes flipped at the last crash. */
    bool failed;     /* The store is fenced, or bytes were flipped: the
                        walk is over. */
    bool exhausted;  /* Out of snapshot ids: the walk is over. */
    uint64_t log_begin;
    uint64_t log_end;
    uint64_t anchor; /* The last checkpoint's op, 0 for none. */
    struct walk_entry entries[WALK_OPS];
    struct walk_client clients[WALK_CLIENTS];
    uint64_t next_number[WALK_CLIENTS];
    struct {
        uint64_t op;
        uint64_t sequence;
        uint32_t kind;
    } expected[WALK_EXPECTED];
    uint32_t expected_count;
    struct walk_stats stats;
};

static struct walk walk;
static const struct vsr_id walk_ids[WALK_CLIENTS] = {
    {0x21, 1}, {0x22, 1}, {0x23, 1}};

static uint8_t walk_byte(void)
{
    if (walk.at >= walk.size) {
        walk.at = walk.size + 1;
        return 0;
    }
    return walk.bytes[walk.at++];
}

#define WALK_REPLICATED 0x80u

/* The configuration from the first byte: sync mode, records per segment,
 * slots, write-behind, writes in flight, durability mode. */
static struct config walk_config(uint8_t bits)
{
    struct config c = base_config();
    uint64_t header_bytes;
    uint64_t max_record;
    uint64_t records = 4 + ((bits >> 1) & 3);

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + records * max_record, BLOCK);
    c.segments = 2;
    c.max_segments = 3 + ((bits >> 3) & 1);
    c.write_behind_bytes = (bits & 0x20) != 0 ? 4 * BLOCK : 2 * BLOCK;
    c.cache_bytes = round_up(c.write_behind_bytes + 2 * max_record +
                                 2 * header_bytes + BLOCK,
                             BLOCK);
    c.inflight_writes = (bits & 0x40) != 0 ? 3 : 2;
    c.sync_mode = (bits & 1) != 0 ? VSR_IO_SYNC_DSYNC : VSR_IO_SYNC_FDATASYNC;
    if ((bits & WALK_REPLICATED) != 0) {
        c.durability = VSR_REPLICATED;
        c.identity.durability = VSR_REPLICATED;
    }
    return c;
}

static uint32_t walk_client_index(struct vsr_id id)
{
    for (uint32_t i = 0; i < WALK_CLIENTS; ++i) {
        if (walk_ids[i].hi == id.hi && walk_ids[i].lo == id.lo) {
            return i;
        }
    }
    return NONE;
}

/* The model's step over transaction `sequence`. */
static void walk_apply(uint64_t sequence)
{
    const struct txn *t = &txns[sequence];

    for (uint32_t i = 0; i < t->store.count; ++i) {
        const struct vsr_change *change = &t->store.changes[i];

        switch (change->type) {
        case VSR_STORE_APPEND:
            for (uint32_t k = 0; k < change->count; ++k) {
                const struct vsr_entry *entry = &t->entries[k];
                uint32_t ci = walk_client_index(entry->request.client);

                CHECK(entry->op < WALK_OPS);
                walk.entries[entry->op].sequence = sequence;
                walk.entries[entry->op].index = k;
                if (ci != NONE &&
                    entry->request.number >= walk.next_number[ci]) {
                    walk.next_number[ci] = entry->request.number + 1;
                }
            }
            if (change->first + change->count > walk.log_end) {
                walk.log_end = change->first + change->count;
            }
            break;
        case VSR_STORE_TRUNCATE:
            if (change->first < walk.log_end) {
                walk.log_end = change->first;
            }
            break;
        case VSR_STORE_TRIM:
            if (change->first > walk.log_begin) {
                walk.log_begin =
                    change->first < walk.log_end ? change->first : walk.log_end;
            }
            break;
        case VSR_STORE_CLIENTS:
            for (uint32_t k = 0; k < change->count; ++k) {
                const struct vsr_client_record *record = &t->records[k];
                uint32_t ci = walk_client_index(record->request.client);

                CHECK(ci != NONE);
                if (record->request.number > walk.clients[ci].number) {
                    walk.clients[ci].sequence = sequence;
                    walk.clients[ci].number = record->request.number;
                    walk.clients[ci].op = record->op;
                    walk.clients[ci].index = k;
                }
                if (record->request.number >= walk.next_number[ci]) {
                    walk.next_number[ci] = record->request.number + 1;
                }
            }
            break;
        case VSR_STORE_PUBLISH_CHECKPOINT:
            walk.anchor = t->checkpoint.op;
            break;
        default:
            break;
        }
    }
    walk.sequence = sequence;
}

/* The model as of `sequence`, from the transactions 1..sequence. */
static void walk_replay(uint64_t sequence)
{
    walk.log_begin = 1;
    walk.log_end = 1;
    walk.anchor = 0;
    memset(walk.entries, 0, sizeof(walk.entries));
    memset(walk.clients, 0, sizeof(walk.clients));
    for (uint32_t i = 0; i < WALK_CLIENTS; ++i) {
        walk.next_number[i] = 1;
    }
    walk.sequence = 0;
    for (uint64_t q = 1; q <= sequence; ++q) {
        walk_apply(q);
    }
}

static void walk_expect(uint64_t op, uint32_t kind, uint64_t sequence)
{
    CHECK(walk.expected_count < WALK_EXPECTED);
    walk.expected[walk.expected_count].op = op;
    walk.expected[walk.expected_count].kind = kind;
    walk.expected[walk.expected_count].sequence = sequence;
    walk.expected_count++;
}

/* Every queued completion must be an expected op, OK; a SYNC's sequence
 * is acknowledged durable. */
static void walk_drain(void)
{
    struct vsr_io_completion completion;

    while (next_completion(&completion)) {
        uint32_t at = NONE;

        for (uint32_t i = 0; i < walk.expected_count; ++i) {
            if (walk.expected[i].op == completion.op) {
                at = i;
            }
        }
        CHECK(at != NONE);
        if (completion.status != VSR_IO_OK) {
            fprintf(stderr, "walk: op %" PRIu64 " kind %" PRIu32 " status %d\n",
                    completion.op, walk.expected[at].kind, completion.status);
        }
        CHECK(completion.status == VSR_IO_OK);
        CHECK(completion.lease == NONE && completion.data == NULL);
        if (walk.expected[at].kind == WALK_SYNC &&
            walk.expected[at].sequence > walk.durable_ack) {
            walk.durable_ack = walk.expected[at].sequence;
        }
        walk.expected[at] = walk.expected[walk.expected_count - 1];
        walk.expected_count--;
    }
}

/* Drives everything submitted to completion, a wanted base fed. */
static void walk_settle(void)
{
    harness_run();
    if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
        feed_base();
        harness_run();
    }
    walk_drain();
}

/* Room for one more op: the core never has more than `operations` ops
 * outstanding (the store sizes its queues and completion ring by it), so
 * the walk takes the completions, or waits for them, first. */
static void walk_room(void)
{
    if (walk.expected_count + 1 >= limits.operations) {
        walk_drain();
    }
    if (walk.expected_count + 1 >= limits.operations) {
        walk_settle();
    }
}

/* Submits a transaction: packed at once it is snapshotted now, held it
 * is driven until it is. */
static void walk_submit(const struct txn *t)
{
    uint64_t op;

    walk_room();
    op = submit(t);
    walk_expect(op, WALK_STORE, t->store.sequence);
    walk_apply(t->store.sequence);
    walk.stats.stores++;
    if (h.store->readable != t->store.sequence) {
        walk.stats.held++;
        walk_settle();
        CHECK(h.store->readable == t->store.sequence);
    }
    snapshot_take();
}

static uint64_t walk_checkpoint_op(void)
{
    return walk.log_end > 1 ? walk.log_end - 1 : 1;
}

/* The transaction of a STORE step: its kind from the action, its shape
 * from `arg`; a log grown long is trimmed instead, a truncation with
 * many versions kept becomes an append. As the core does, it trims no
 * further than the checkpoint and truncates nothing the checkpoint
 * covers, or an append takes its place. */
static const struct txn *walk_txn(uint8_t action, uint8_t arg)
{
    uint64_t q = walk.sequence + 1;
    uint64_t begin = walk.log_begin;
    uint64_t end = walk.log_end;
    uint64_t kept = walk.anchor + 1 < end ? walk.anchor + 1 : end - 1;
    uint64_t cut = (walk.anchor > begin ? walk.anchor : begin) + 1;
    struct vsr_id ids[2];
    uint64_t numbers[2];
    uint64_t ops[2];
    uint32_t ci = arg % WALK_CLIENTS;
    uint32_t count = 1 + ((arg >> 2) & 3);
    size_t body = (size_t)(arg >> 2) * 4;
    struct txn *t;

    if (q == 1) {
        return txn_identity(1, VSR_MEMBER_FULL);
    }
    if (end - begin > WALK_MAX_LOG && kept > begin) {
        return txn_trim(q, kept);
    }
    switch (action) {
    case 4:
        t = txn_begin(q);
        txn_entries(t, end, 1 + ((arg >> 2) % 3), body, walk_ids[ci],
                    walk.next_number[ci]);
        return txn_finish(t);
    case 5:
        if (end <= cut || h.store->versions_count > 100) {
            break;
        }
        t = txn_begin(q);
        txn_add(t, VSR_STORE_TRUNCATE,
                end - 1 < cut + arg % 3 ? cut : end - 1 - (arg % 3), 0, NULL);
        if ((arg & 0x80) != 0) {
            struct vsr_id none = {0, 0};

            txn_entries(t, t->changes[0].first, count, body, none, 0);
        }
        return txn_finish(t);
    case 6:
        if (kept <= begin) {
            break;
        }
        return txn_trim(q, begin + 1 + (arg % 4) < kept ? begin + 1 + (arg % 4)
                                                        : kept);
    case 7:
        ids[0] = walk_ids[ci];
        ids[1] = walk_ids[(ci + 1) % WALK_CLIENTS];
        numbers[0] = walk.next_number[ci];
        numbers[1] = walk.next_number[(ci + 1) % WALK_CLIENTS];
        ops[0] = walk_checkpoint_op();
        ops[1] = ops[0];
        return txn_clients(q, 1 + ((arg >> 2) & 1), ids, numbers, ops,
                           (size_t)(arg >> 3) % 65);
    case 8:
        return txn_hard(q, VSR_MEMBER_FULL);
    default:
        break;
    }
    return txn_append(q, count, body);
}

/* A capture of the table under a fresh id, then its PUBLISH. */
static void walk_publish(void)
{
    struct vsr_id id = {0x60 + walk.captures, 1};

    if (walk.sequence == 0) {
        walk_submit(walk_txn(0, 8));
        return;
    }
    if (walk.captures + 1 >= FEEDS) {
        walk.exhausted = true;
        return;
    }
    if (walk.log_end == 1) {
        walk_submit(txn_append(walk.sequence + 1, 1, 8)); /* Its op. */
    }
    walk_settle();
    harness_capture(id);
    walk.captures++;
    walk.stats.captures++;
    walk_submit(txn_publish(walk.sequence + 1, id, walk_checkpoint_op()));
    walk_settle();
}

static void walk_reclaim(uint64_t oldest)
{
    walk_room();
    walk_expect(submit_reclaim(oldest), WALK_RECLAIM, oldest);
    walk.stats.reclaims++;
}

/* A SYNC of `sequence`; the replicated walk models ordinary write-behind
 * and advances time for the store's periodic flush instead. */
static void walk_sync(uint64_t sequence)
{
    if (walk.c.durability == VSR_REPLICATED) {
        h.now += UINT64_C(100000000); /* flush_interval_ns is 0. */
        harness_poll();
        return;
    }
    walk_room();
    walk_expect(submit_sync(sequence), WALK_SYNC, sequence);
    walk.stats.syncs++;
}

/* What the core does so that slots free: once no slot is free, a fresh
 * record at the log's end, a capture and its PUBLISH, a TRIM to it, a
 * RECLAIM after each; then everything but the current slot is below
 * the floor. A log grown long gets the PUBLISH that lets walk_txn trim
 * it. */
static void walk_housekeep(void)
{
    if (walk.sequence == 0 || walk.exhausted) {
        return;
    }
    if (walk.log_end - walk.log_begin > WALK_MAX_LOG &&
        walk.anchor < walk.log_begin) {
        walk_publish();
        return;
    }
    for (uint32_t slot = 0; slot < h.store->slots; ++slot) {
        uint32_t phase = h.store->segments[slot].phase;

        if (phase == VSR_IO_SEGMENT_FREE || phase == VSR_IO_SEGMENT_FREEING) {
            return;
        }
    }
    walk_settle();
    walk_submit(txn_append(walk.sequence + 1, 1, 8));
    walk_reclaim(h.store->readable);
    walk_settle();
    walk_publish();
    walk_reclaim(h.store->readable);
    walk_settle();
    if (walk.exhausted) {
        return;
    }
    walk_submit(txn_trim(walk.sequence + 1, walk.log_end - 1));
    walk_reclaim(h.store->readable);
    walk_settle();
}

/* The base file of the current base, as the snapshot module keeps it
 * open: rewritten from its feed after a recovery. */
static void feed_install(struct vsr_id id)
{
    struct base_feed *file = feed_of(id, false);

    CHECK(file != NULL);
    base_file_write(file->records, file->count, file->offsets);
}

/* [first, end) of the log reads back as the model's entries. */
static void walk_check_log(uint64_t first, uint64_t end)
{
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    uint32_t reads = disk.reads;
    uint32_t lease = NONE;

    while (first < end) {
        uint64_t op =
            load_log(h.store->readable, first, end, 4, limits.message_bytes);

        harness_run();
        loaded = expect_loaded(op, VSR_IO_OK, &lease);
        /* A cold batch is cut to a slab: at least one entry comes. */
        CHECK(loaded->count >= 1 && loaded->count <= end - first);
        CHECK(loaded->next == first + loaded->count);
        CHECK(loaded->sequence == h.store->readable);
        entries = loaded->items;
        for (uint32_t i = 0; i < loaded->count; ++i) {
            const struct walk_entry *e = &walk.entries[first + i];

            CHECK(e->sequence != 0);
            check_entry(&entries[i], &txns[e->sequence], e->index);
        }
        release_lease(lease);
        walk.stats.loads++;
        if (disk.reads > reads) {
            walk.stats.cold++;
        }
        first = loaded->next;
    }
}

/* The client's latest completed record reads back as the model's. */
static void walk_check_client(uint32_t ci)
{
    const struct walk_client *m = &walk.clients[ci];
    const struct vsr_loaded *loaded;
    uint32_t reads = disk.reads;
    uint32_t lease = NONE;
    uint64_t op = load_client(h.store->readable, walk_ids[ci]);

    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    if (m->number == 0) {
        CHECK(loaded->count == 0);
    } else {
        const struct txn *t = &txns[m->sequence];
        const struct vsr_client_record *record = loaded->items;
        uint64_t size = t->records[m->index].result.data.size;

        CHECK(loaded->count == 1);
        if (record->request.number != m->number || record->op != m->op) {
            fprintf(stderr,
                    "walk: client %u loaded number %" PRIu64 " op %" PRIu64
                    ", the model's %" PRIu64 " op %" PRIu64
                    " (sequence %" PRIu64 ")\n",
                    ci, record->request.number, record->op, m->number, m->op,
                    m->sequence);
        }
        CHECK(record->request.number == m->number && record->op == m->op);
        CHECK(record->result.data.size == size);
        if (size > 0) {
            CHECK(record->result.data.count == 1 &&
                  memcmp(record->result.data.spans[0].data,
                         t->results[m->index], (size_t)size) == 0);
        }
    }
    release_lease(lease);
    walk.stats.loads++;
    if (disk.reads > reads) {
        walk.stats.cold++;
    }
}

/* The client's retained entry is its latest in the model's log. */
static void walk_check_request(uint32_t ci)
{
    const struct vsr_loaded *loaded;
    uint32_t reads = disk.reads;
    uint32_t lease = NONE;
    uint64_t found = 0;
    uint64_t op;

    for (uint64_t at = walk.log_end; at > walk.log_begin && found == 0; --at) {
        const struct walk_entry *e = &walk.entries[at - 1];
        const struct vsr_entry *entry = &txns[e->sequence].entries[e->index];

        if (e->sequence != 0 &&
            walk_client_index(entry->request.client) == ci) {
            found = at - 1;
        }
    }
    op = load_request(h.store->readable, walk_ids[ci]);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    if (found == 0) {
        CHECK(loaded->count == 0);
    } else {
        const struct vsr_entry *entry = loaded->items;
        const struct walk_entry *e = &walk.entries[found];

        CHECK(loaded->count == 1 && entry->op == found);
        check_entry(entry, &txns[e->sequence], e->index);
    }
    release_lease(lease);
    walk.stats.loads++;
    if (disk.reads > reads) {
        walk.stats.cold++;
    }
}

/* Everything the model holds reads back. */
static void walk_audit(void)
{
    for (uint64_t first = walk.log_begin; first < walk.log_end; first += 4) {
        walk_check_log(first,
                       first + 4 < walk.log_end ? first + 4 : walk.log_end);
    }
    for (uint32_t ci = 0; ci < WALK_CLIENTS; ++ci) {
        walk_check_client(ci);
        walk_check_request(ci);
    }
}

/* The segment table after a recovery is the checker's. */
static void walk_check_segments(const struct checked *c)
{
    CHECK(h.store->slots == c->slots);
    for (uint32_t slot = 0; slot < c->slots; ++slot) {
        const struct vsr_io_segment *segment = &h.store->segments[slot];

        CHECK(segment->number == c->number[slot]);
        if (segment->number == 0) {
            CHECK(segment->phase == VSR_IO_SEGMENT_FREE);
        } else if (slot == c->last_slot) {
            CHECK(segment->phase == VSR_IO_SEGMENT_OPEN);
        } else {
            CHECK(segment->phase == VSR_IO_SEGMENT_SEALED);
        }
    }
    CHECK(h.store->current == c->last_slot);
    CHECK(h.store->file_head == c->resume);
    CHECK(h.store->run == c->superblock_run + 1);
    CHECK(h.store->start_slot == c->start_slot);
    CHECK(h.store->start_segment == c->start_segment);
}

/* A crash: perhaps with a STORE and a SYNC just submitted and the next
 * write torn, perhaps losing unflushed blocks, perhaps flipping bytes;
 * then the recovery, checked. */
static void walk_crash(uint8_t arg)
{
    const struct vsr_loaded *loaded = NULL;
    struct checked checked;
    uint32_t lease = NONE;
    uint64_t packed;
    uint64_t media;
    int32_t status;
    static unsigned char image[DISK_BYTES];
    uint64_t size;

    walk.corrupting = false;
    walk_housekeep();
    if ((arg & 1) != 0 && !walk.exhausted) {
        /* Read in order: the order of a call's arguments is the
         * compiler's, and a walk must replay under both. */
        uint8_t action = walk_byte();
        uint8_t shape = walk_byte();
        const struct txn *t = walk_txn(action % 9, shape);
        uint64_t op;

        walk_room();
        op = submit(t);

        walk_expect(op, WALK_STORE, t->store.sequence);
        walk_apply(t->store.sequence);
        walk.stats.stores++;
    }
    if ((arg & 2) != 0 && h.store->readable > 0) {
        walk_sync(h.store->readable);
    }
    if ((arg & 4) != 0) {
        disk.tear_armed = 1;
        disk.tear_blocks = (arg >> 3) & 3;
        walk.stats.torn++;
    }
    harness_run(); /* Until the lost completion stalls it. */
    disk.tear_armed = 0;
    packed = h.store->readable;
    /* The sequence on media, which no crash loses: freeing counted on
     * every revision from it on (decisions/freeing-floor). */
    media = walk.c.sync_mode == VSR_IO_SYNC_DSYNC ? h.store->written
                                                  : h.store->flushed;
    CHECK(walk.c.durability == VSR_REPLICATED ? h.store->durable == media
                                              : h.store->durable <= media);
    if (packed > 0) {
        snapshot_take();
    }
    if ((arg & 0x40) != 0 && walk.c.sync_mode == VSR_IO_SYNC_FDATASYNC) {
        for (uint64_t at = 0; at < disk.size / BLOCK; ++at) {
            if (disk.dirty[at] != 0 && (walk_byte() & 1) != 0) {
                disk_lose_block(at);
                walk.stats.lost++;
            }
        }
    }
    if ((arg & 0xF0) == 0xF0) {
        uint32_t flips = 1 + walk_byte() % 2;

        for (uint32_t i = 0; i < flips; ++i) {
            uint64_t offset = walk_byte();
            unsigned char bit;

            offset = offset << 8 | walk_byte();
            offset = (offset << 8 | walk_byte()) % disk.size;
            bit = (unsigned char)(1u << (walk_byte() & 7));
            /* On media: a later crash reverting the block to its flushed
             * content keeps the flip. */
            disk_image[offset] ^= bit;
            disk_flushed[offset] ^= bit;
            walk.stats.flips++;
        }
        walk.corrupting = true;
    }
    disk_crash(false);
    walk.stats.crashes++;
    txn_salt = (uint32_t)walk.stats.crashes; /* The next run's bytes. */
    walk.expected_count = 0;
    harness_open_keep(&walk.c, true);
    checked_image(&checked); /* Before the recovery's superblock write. */
    if (walk.trace) {
        checked_dump();
    }
    size = disk.size;
    if (walk.corrupting) {
        memcpy(image, disk_image, sizeof(image));
    }
    status = harness_recover(VSR_START_RECOVER, &loaded, &lease);
    if (status != checked.status ||
        checked.damaged != (h.store->damaged != VSR_IO_STORE_NOT_DAMAGED) ||
        (status == VSR_IO_OK && loaded->sequence != checked.sequence)) {
        fprintf(stderr,
                "walk: recovery %d/%" PRIu64
                " damage %u, the checker %d/%" PRIu64 " (floor %" PRIu64
                ") damage %d\n",
                status, status == VSR_IO_OK ? loaded->sequence : 0,
                h.store->damaged, checked.status, checked.sequence,
                checked.floor, checked.damaged ? 1 : 0);
        CHECK(false);
    }
    switch (status) {
    case VSR_IO_OK:
        CHECK(loaded->count == 1 && loaded->sequence <= packed);
        CHECK(((const struct vsr_recovered *)loaded->items)->sequence ==
              loaded->sequence);
        CHECK(walk.corrupting || loaded->sequence >= walk.durable_ack);
        CHECK(walk.corrupting || loaded->sequence >= media);
        if (loaded->sequence < media) {
            /* Flipped bytes cut records on media no floor covers, which
             * recovery takes for a torn tail (the residual of
             * decisions/durable-floor): slots freed for the revisions from
             * `media` on may hold what this older row needs, so it is not
             * checked against the model. The walk ends below. */
            release_lease(lease);
            walk.stats.recovered++;
            break;
        }
        walk_replay(loaded->sequence);
        walk.durable_ack = loaded->sequence;
        release_lease(lease);
        snapshot_check(walk.sequence);
        walk_check_segments(&checked);
        if (feed.fed) {
            feed_install(feed.id);
        }
        walk_audit();
        walk_reclaim(h.store->readable); /* The core's floor. */
        walk_settle();
        walk.stats.recovered++;
        break;
    case VSR_IO_NOT_FOUND:
        if (checked.damaged) {
            /* Set aside as it was, and the store starts empty. */
            CHECK(walk.corrupting);
            expect_log_aside(image, size);
            CHECK(h.store->damaged == VSR_IO_STORE_DAMAGED_LOG);
            CHECK(h.store->aside_files == 1 && h.store->readable == 0);
            CHECK(h.store->log_end == 0 && h.store->clients_count == 0);
            walk.stats.aside++;
            break;
        }
        CHECK(walk.corrupting || (walk.durable_ack == 0 && media == 0));
        walk_replay(0);
        walk.durable_ack = 0;
        walk_check_segments(&checked);
        walk.stats.not_found++;
        break;
    default:
        CHECK(false);
        break;
    }
    /* After flipped bytes the walk ends once their recovery is checked:
     * the records a flip cut off stay on media, CRC-valid behind the
     * damage, and a later crash that loses the block a new run rewrote
     * over the damage can bring them back (an unacknowledged suffix of an
     * older run), which the model of the log cannot follow. */
    if (walk.corrupting) {
        walk.failed = true;
    }
}

/* The disk fails for now: the next writes, flushes or growths end with an
 * error a wait ends, or short, and keep what the fault's bits choose. */
static void walk_fault(uint8_t arg)
{
    static const uint8_t opcodes[4] = {VSR_IO_SQE_WRITE, VSR_IO_SQE_WRITE,
                                       VSR_IO_SQE_FSYNC, VSR_IO_SQE_FALLOCATE};
    static const int32_t errors[4] = {-EIO, -ENOSPC, -ENOMEM, 0};
    uint8_t opcode = opcodes[arg & 3];
    int32_t error = errors[(arg >> 5) & 3];

    disk.fail_opcode = opcode;
    disk.fail_times = 1 + ((arg >> 2) & 7);
    disk.fail_result = opcode != VSR_IO_SQE_WRITE && error == 0 ? -EIO : error;
    disk.fail_bits = (arg & 0x80) != 0 ? arg : 0;
}

static void walk_step(uint8_t action, uint8_t arg)
{
    uint32_t ci = arg % WALK_CLIENTS;

    if (walk.trace) {
        fprintf(stderr,
                "walk: step %" PRIu64 " action %u arg %u: readable %" PRIu64
                " written %" PRIu64 " flushed %" PRIu64 " durable ack %" PRIu64
                " reclaim %" PRIu64 "/%" PRIu64 " base %" PRIu64 "/%" PRIu64
                " pending %" PRIu64 "\n",
                walk.stats.steps, action, arg, h.store->readable,
                h.store->written, h.store->flushed, walk.durable_ack,
                h.store->reclaim, h.store->reclaimed, h.store->client_base,
                h.store->client_base_floor, h.store->client_base_pending);
    }
    h.now += (uint64_t)(action >> 4) * 10000000; /* Idle writes fire. */
    switch (action & 15) {
    case 3:
        walk_fault(arg);
        break;
    case 9:
        walk_housekeep(); /* A PUBLISH is a record too. */
        if (!walk.exhausted) {
            walk_publish();
        }
        break;
    case 10:
        if (h.store->readable > 0) {
            /* A little behind the packed sequence, never below 1. */
            uint64_t sequence =
                h.store->readable > arg % 3 ? h.store->readable - arg % 3 : 1;

            walk_sync(sequence);
            if ((arg & 4) != 0) {
                walk_settle();
            }
        }
        break;
    case 11:
        walk_reclaim(h.store->readable > arg % 6 ? h.store->readable - arg % 6
                                                 : 0);
        break;
    case 12:
        walk_settle();
        if (walk.log_end > walk.log_begin) {
            uint64_t span = walk.log_end - walk.log_begin;
            uint64_t first = walk.log_begin + (uint64_t)arg * 7u % span;
            uint64_t end = first + 1 + ((arg >> 3) & 3);

            walk_check_log(first, end < walk.log_end ? end : walk.log_end);
        }
        walk_check_client(ci);
        walk_check_request(ci);
        break;
    case 13:
        harness_poll();
        break;
    case 14:
        walk_crash(arg);
        break;
    case 15:
        walk_settle();
        break;
    default:
        walk_housekeep();
        if (!walk.exhausted) {
            walk_submit(walk_txn(action & 15, arg));
        }
        break;
    }
}

/* One walk over `bytes`: the configuration, then two bytes per step. */
static void walk_run(const uint8_t *bytes, size_t size)
{
    memset(&walk, 0, sizeof(walk));
    walk.trace = getenv("VSR_WALK_TRACE") != NULL;
    disk_trace = walk.trace;
    walk.bytes = bytes;
    walk.size = size;
    walk.c = walk_config(walk_byte());
    walk_replay(0);
    harness_open(&walk.c);
    harness_start(VSR_START_NEW);
    while (walk.at < walk.size && !walk.failed && !walk.exhausted &&
           walk.sequence + 8 < SNAPSHOTS && walk.log_end + 8 < WALK_OPS) {
        uint8_t action = walk_byte();
        uint8_t arg = walk_byte();

        walk.stats.steps++;
        walk_step(action, arg);
    }
    if (!walk.failed) {
        walk_settle();
        walk_audit();
    }
    harness_close();
}

/* splitmix64 over the seed. */
static void walk_bytes(uint64_t seed, uint8_t *bytes, size_t size)
{
    uint64_t state = seed;

    for (size_t i = 0; i < size; i += 8) {
        uint64_t z;

        state += UINT64_C(0x9E3779B97F4A7C15);
        z = state;
        z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
        z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
        z ^= z >> 31;
        for (size_t b = 0; b < 8 && i + b < size; ++b) {
            bytes[i + b] = (uint8_t)(z >> (8 * b));
        }
    }
}

/* A seeded walk, its seed and statistics printed; the bytes go to the
 * fuzz corpus when VSR_RECOVERY_CORPUS names a directory. */
static void walk_seeded(uint64_t seed, size_t size, uint32_t durability)
{
    static uint8_t bytes[WALK_BYTES];
    const char *corpus = getenv("VSR_RECOVERY_CORPUS");
    const char *mode = durability == VSR_REPLICATED ? "replicated" : "durable";
    const struct walk_stats *s = &walk.stats;

    CHECK(size <= sizeof(bytes));
    walk_bytes(seed, bytes, size);
    if (size > 0) {
        bytes[0] =
            (uint8_t)((bytes[0] & ~WALK_REPLICATED) |
                      (durability == VSR_REPLICATED ? WALK_REPLICATED : 0));
    }
    if (corpus != NULL) {
        char path[512];
        FILE *file;

        CHECK(snprintf(path, sizeof(path), "%s/walk-%016" PRIx64 "-%s", corpus,
                       seed, mode) < (int)sizeof(path));
        file = fopen(path, "wb");
        CHECK(file != NULL && fwrite(bytes, 1, size, file) == size);
        CHECK(fclose(file) == 0);
    }
    /* On stderr, unbuffered: a failing walk names its seed. */
    fprintf(stderr, "store: walk seed %" PRIu64 " (%s, %s)\n", seed, mode,
            size > 0 && (bytes[0] & 1) != 0 ? "dsync" : "fdatasync");
    walk_run(bytes, size);
    fprintf(stderr,
            "store: walk seed %" PRIu64 ": %" PRIu64 " steps, %" PRIu64
            " stores (%" PRIu64 " held), %" PRIu64 " syncs, %" PRIu64
            " reclaims, %" PRIu64 " loads (%" PRIu64 " cold), %" PRIu64
            " captures, %" PRIu64 " crashes (%" PRIu64 " torn, %" PRIu64
            " blocks lost, %" PRIu64 " flips), %" PRIu32 " writes and %" PRIu32
            " flushes failed: %" PRIu64 " recovered, %" PRIu64
            " not found, %" PRIu64 " set aside\n",
            seed, s->steps, s->stores, s->held, s->syncs, s->reclaims, s->loads,
            s->cold, s->captures, s->crashes, s->torn, s->lost, s->flips,
            disk.failed_writes, disk.failed_flushes, s->recovered, s->not_found,
            s->aside);
}

static void walk_all(uint32_t durability)
{
    static const uint64_t seeds[] = {1, 3, 5, 7, 8, 12, 23, 25, 31, 51, 53, 76};
    struct walk_stats total;
    uint64_t failed_writes = 0;
    uint64_t failed_flushes = 0;

    memset(&total, 0, sizeof(total));
    for (size_t i = 0; i < sizeof(seeds) / sizeof(seeds[0]); ++i) {
        walk_seeded(seeds[i], WALK_BYTES, durability);
        total.cold += walk.stats.cold;
        total.held += walk.stats.held;
        total.recovered += walk.stats.recovered;
        total.torn += walk.stats.torn;
        total.lost += walk.stats.lost;
        total.captures += walk.stats.captures;
        total.aside += walk.stats.aside;
        failed_writes += disk.failed_writes;
        failed_flushes += disk.failed_flushes;
    }
    CHECK(failed_writes > 0 && failed_flushes > 0);
    CHECK(total.cold > 0 && total.held > 0 && total.recovered > 0);
    CHECK(total.torn > 0 && total.lost > 0 && total.captures > 0);
    CHECK(total.aside > 0);
}

static void test_walk(void)
{
    walk_all(VSR_DURABLE);
    walk_all(VSR_REPLICATED);
}

/* Walks the recovery fuzzer broke: more SYNCs than the core's
 * `operations` bound before they complete, and more RECLAIMs than the
 * store's completion ring holds (the walk waits as the core would: the
 * fuzzer's first crash was the store refusing the seventeenth SYNC). */
static void test_walk_bounds(void)
{
    uint8_t bytes[1 + 2 * (3 + 40 + 70)];
    size_t n = 0;

    bytes[n++] = 0; /* FDATASYNC, the smallest configuration. */
    for (uint32_t i = 0; i < 3; ++i) {
        bytes[n++] = 2; /* Transaction 1 (IDENTITY), then APPENDs. */
        bytes[n++] = 0;
    }
    for (uint32_t i = 0; i < 40; ++i) {
        bytes[n++] = 10; /* A SYNC of the packed sequence, not waited. */
        bytes[n++] = 0;
    }
    for (uint32_t i = 0; i < 70; ++i) {
        bytes[n++] = 11; /* A RECLAIM of the packed sequence. */
        bytes[n++] = 0;
    }
    CHECK(n == sizeof(bytes));
    walk_run(bytes, n);
    CHECK(!walk.failed && walk.stats.syncs == 40 && walk.stats.reclaims >= 70);
    /* PUBLISH steps alone: each is a record, so the walk reclaims before
     * them as before any STORE (the fuzzer's second crash: the slots
     * filled under a RECLAIM that never moved and a STORE failed). */
    n = 1;
    for (uint32_t i = 0; i < 100; ++i) {
        bytes[n++] = 9;
        bytes[n++] = 0;
    }
    walk_run(bytes, n);
    CHECK(!walk.failed && walk.stats.captures >= 100);
}

/* -------------------------------------------------------------------------
 * Review: errors during creation, the idle floor on media
 * ---------------------------------------------------------------------- */

/* Starts an open without driving it: the RECOVERY load's op. */
static uint64_t open_load(uint32_t mode)
{
    struct vsr_store_read read;
    uint64_t op = next_op();

    memset(&read, 0, sizeof(read));
    read.type = VSR_LOAD_RECOVERY;
    vsr_io_store_open(h.store, mode, &h.identity, op, &read);
    CHECK(h.store->state == VSR_IO_STORE_OPENING);
    return op;
}

/* Completes pending SQEs, preparing more, until one of `opcode` is
 * pending, whose index is returned. */
static uint32_t run_until(uint8_t opcode)
{
    for (unsigned rounds = 0; rounds < 1000; ++rounds) {
        uint32_t at;

        harness_poll();
        harness_prepare();
        at = pending_of(opcode);
        if (at != NONE) {
            return at;
        }
        at = pending_first();
        CHECK(at != NONE);
        harness_complete(at);
    }
    CHECK(false);
    return NONE;
}

/* A write or flush error while the log is created fences the store: the
 * RECOVERY load, or the STOREs RECOVER's warm-up held, complete FAILED
 * rather than never. */
static void test_review_create_error(void)
{
    struct config c = base_config();
    uint64_t op;
    uint64_t store_op;
    uint32_t at;

    c.durability = VSR_REPLICATED;
    /* The first segment's header write fails. */
    harness_open(&c);
    op = open_load(VSR_START_NEW);
    run_except(2 * BLOCK);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset == 2 * BLOCK);
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    disk.fail_write = -EIO;
    harness_complete(at);
    harness_run();
    CHECK(h.store->state == VSR_IO_STORE_FAILED && h.store->error == -EIO);
    expect_completion(op, VSR_IO_FAILED);
    expect_no_completion();
    harness_close();
    /* The flush after it fails, with a STORE held by RECOVER's
     * warm-up. */
    harness_open(&c);
    op = open_load(VSR_START_RECOVER);
    at = run_until(VSR_IO_SQE_FSYNC);
    expect_completion(op, VSR_IO_NOT_FOUND);
    CHECK(h.store->state == VSR_IO_STORE_CREATING);
    store_op = submit(txn_append(1, 1, 50));
    CHECK(h.store->stores_count == 1);
    disk.fail_flush = -EIO;
    harness_complete(at);
    harness_run();
    CHECK(h.store->state == VSR_IO_STORE_FAILED && h.store->error == -EIO);
    expect_completion(store_op, VSR_IO_FAILED);
    expect_no_completion();
    harness_close();
    /* The superblock write fails (DSYNC). */
    c.sync_mode = VSR_IO_SYNC_DSYNC;
    harness_open(&c);
    op = open_load(VSR_START_NEW);
    at = run_until(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset == 0);
    disk.fail_write = -EIO;
    harness_complete(at);
    harness_run();
    CHECK(h.store->state == VSR_IO_STORE_FAILED && h.store->error == -EIO);
    expect_completion(op, VSR_IO_FAILED);
    expect_no_completion();
    harness_close();
}

/* The idle superblock write persists the durable floor
 * (decisions/durable-floor): in FDATASYNC mode the write alone leaves it in the
 * page cache, so a flush follows it, and a crash losing every unflushed block
 * keeps the floor. An O_DSYNC write needs none. */
static void test_review_idle_flush(void)
{
    struct config c = base_config();
    struct vsr_io_wire_superblock superblock;
    const struct vsr_loaded *loaded = NULL;
    uint32_t lease = NONE;
    uint64_t sync_op;
    uint32_t at;

    c.flush_interval_ns = 0; /* 100 ms. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_identity(1, VSR_MEMBER_FULL)), VSR_IO_OK);
    sync_op = submit_sync(1);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    CHECK(h.store->durable == 1 && h.store->superblock_floor == 0);
    h.now += UINT64_C(100000000);
    harness_poll();
    CHECK(h.store->superblock_dirty == 1);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    /* Copy B: the identity's rewrite took copy A. */
    CHECK(at != NONE && h.pending[at].sqe.offset == BLOCK);
    harness_complete(at);
    CHECK(h.store->superblock_floor == 1);
    harness_poll();
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_FSYNC);
    CHECK(at != NONE);
    harness_complete(at);
    harness_poll();
    CHECK(harness_prepare() == 0);
    expect_no_completion();
    disk_crash(true);
    read_superblock(1, &superblock);
    CHECK(superblock.durable_floor == 1 && superblock.revision == 3);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == 1 && h.store->superblock_floor == 1);
    release_lease(lease);
    harness_close();
    /* DSYNC: on media at the write's completion. */
    c.sync_mode = VSR_IO_SYNC_DSYNC;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    sync_op = submit_sync(1);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    h.now += UINT64_C(100000000);
    harness_poll();
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(h.store->superblock_floor == 1);
    harness_poll();
    CHECK(harness_prepare() == 0);
    harness_close();
}

/* An APPEND at `sequence` whose record is exactly `bytes` long, or NULL
 * when no shape of up to four entries and 256-byte bodies is. */
static const struct txn *txn_sized(uint64_t sequence, uint64_t bytes)
{
    for (uint32_t count = 1; count <= 4; ++count) {
        for (size_t body = 0; body <= 256; body += 8) {
            const struct txn *t = txn_append(sequence, count, body);

            if (t->bytes == bytes) {
                return t;
            }
        }
    }
    return NULL;
}

/* A segment filled to its last byte: the recovered log resumes at the
 * segment's end (an empty extent there), the next record opens the next
 * segment, and a second recovery finds both. */
static void test_review_full_segment(void)
{
    struct config c = plain_config();
    uint64_t sequence = 1;
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    for (;;) {
        uint64_t used = h.store->segments[h.store->current].used;
        const struct txn *t;

        CHECK(h.store->head % c.cache_bytes + c.segment_bytes - used <=
              c.cache_bytes); /* No wrap padding to count. */
        if (used == c.segment_bytes) {
            break; /* The fillers filled it exactly. */
        }
        t = txn_sized(sequence + 1, c.segment_bytes - used);
        if (t == NULL) {
            t = txn_append(sequence + 1, 1, 100);
        }
        store_run(t);
        sequence++;
        CHECK(sequence < 64);
    }
    CHECK(h.store->current == 0 && h.store->head % BLOCK == 0);
    CHECK(h.store->segments[0].used == c.segment_bytes);
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_recovered(&c, sequence);
    CHECK(h.store->current == 0 && h.store->slots == 2);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_OPEN &&
          h.store->segments[0].used == c.segment_bytes);
    CHECK(h.store->file_head == slot_offset(0) + c.segment_bytes);
    store_run(txn_append(++sequence, 2, 100));
    CHECK(h.store->current == 1 && h.store->segments[1].number == 2);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    store_run(txn_append(++sequence, 2, 100));
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_recovered(&c, sequence);
    CHECK(h.store->current == 1 && h.store->segments[0].number == 1);
    harness_close();
}

/* -------------------------------------------------------------------------
 * Failed operations of an open (store-open.md, "Shortages and errors")
 * ---------------------------------------------------------------------- */

/* The store's classes: a shortage is every errno of the engine's shortage
 * list (decisions/errno-classes), and no room, an unreadable range and an
 * error are what store-open.md's table says. */
static void test_fault_classes(void)
{
    static const struct {
        int32_t result;
        enum vsr_io_store_fault fault;
    } table[] = {
        {-ENOMEM, VSR_IO_STORE_FAULT_SHORTAGE},
        {-ENOBUFS, VSR_IO_STORE_FAULT_SHORTAGE},
        {-EAGAIN, VSR_IO_STORE_FAULT_SHORTAGE},
        {-EBUSY, VSR_IO_STORE_FAULT_SHORTAGE},
        {-EINTR, VSR_IO_STORE_FAULT_SHORTAGE},
        {-EMFILE, VSR_IO_STORE_FAULT_SHORTAGE},
        {-ENFILE, VSR_IO_STORE_FAULT_SHORTAGE},
        {-ENOSPC, VSR_IO_STORE_FAULT_ROOM},
        {-EDQUOT, VSR_IO_STORE_FAULT_ROOM},
        {-EIO, VSR_IO_STORE_FAULT_RANGE},
        {-ENODATA, VSR_IO_STORE_FAULT_RANGE},
        {-EILSEQ, VSR_IO_STORE_FAULT_RANGE},
        {-EBADMSG, VSR_IO_STORE_FAULT_RANGE},
        {-EUCLEAN, VSR_IO_STORE_FAULT_RANGE},
        {-EINVAL, VSR_IO_STORE_FAULT_ERROR},
        {-EACCES, VSR_IO_STORE_FAULT_ERROR},
        {-EROFS, VSR_IO_STORE_FAULT_ERROR},
        {-ENOENT, VSR_IO_STORE_FAULT_ERROR},
        {-EADDRINUSE, VSR_IO_STORE_FAULT_ERROR},
        {-ECANCELED, VSR_IO_STORE_FAULT_ERROR},
        {-EDOM, VSR_IO_STORE_FAULT_ERROR},
        {-4095, VSR_IO_STORE_FAULT_ERROR},
    };

    for (size_t i = 0; i < ARRAY_COUNT(table); ++i) {
        CHECK(vsr_io_store_fault(table[i].result) == table[i].fault);
    }
}

#define WAIT_MS UINT64_C(1000000)
#define OPEN_RECORDS 32u

static const int32_t shortages[] = {ENOMEM, EAGAIN, EMFILE,
                                    ENFILE, ENOSPC, EDQUOT};
static const int32_t media_errors[] = {-EIO, -ENODATA, -EILSEQ, -EBADMSG,
                                       -EUCLEAN};

/* What an open starts from: an empty directory, or a log of two slots, the
 * second free, saved so that every open of a test finds the same. */
struct open_case {
    struct config config;
    bool recovers;
    struct disk disk;
    unsigned char image[DISK_BYTES];
    struct record records[OPEN_RECORDS]; /* Of an open without a fault. */
    uint32_t count;
};

static struct open_case open_case;

static uint64_t open_case_start(uint32_t mode)
{
    if (open_case.recovers) {
        disk = open_case.disk;
        memcpy(disk_image, open_case.image, sizeof(disk_image));
        memcpy(disk_flushed, open_case.image, sizeof(disk_flushed));
    }
    harness_open_keep(&open_case.config, open_case.recovers);
    return open_load(mode);
}

static void open_case_init(bool recovers, uint32_t mode, uint8_t sync_mode)
{
    uint32_t at;

    memset(&open_case, 0, sizeof(open_case));
    open_case.config = plain_config();
    open_case.config.sync_mode = sync_mode;
    open_case.recovers = recovers;
    if (recovers) {
        harness_open(&open_case.config);
        harness_start(VSR_START_NEW);
        plain_run(6, 6);
        CHECK(h.store->slots == 2 && h.store->segments[1].number == 0);
        harness_close();
        disk_crash(false);
        open_case.disk = disk;
        memcpy(open_case.image, disk_image, sizeof(disk_image));
    }
    (void)open_case_start(mode);
    while ((at = open_next()) != NONE) {
        CHECK(open_case.count < OPEN_RECORDS);
        open_case.records[open_case.count++] = record_of(&h.pending[at].sqe);
        harness_complete(at);
    }
    CHECK(h.store->state == VSR_IO_STORE_READY);
    harness_close();
}

/* The open ended well: the RECOVERY load's answer, and a store that takes a
 * STORE and recovers it. */
static void open_case_ready(uint64_t op)
{
    uint64_t sequence = open_case.recovers ? 6 : 0;
    uint32_t lease = NONE;
    struct vsr_io_store_status status;

    CHECK(h.store->state == VSR_IO_STORE_READY);
    vsr_io_store_status(h.store, &status);
    CHECK(status.waiting == 0 && status.error == 0);
    CHECK(!vsr_io_store_waiting(h.store));
    if (open_case.recovers) {
        CHECK(expect_loaded(op, VSR_IO_OK, &lease)->sequence == sequence);
        release_lease(lease);
        disk_after_recovery();
    } else {
        expect_completion(op, VSR_IO_NOT_FOUND);
    }
    expect_no_completion();
    CHECK(disk.exists && !disk.tmp);
    op = submit(sequence == 0 ? txn_identity(1, VSR_MEMBER_FULL)
                              : txn_append(sequence + 1, 2, 100));
    harness_run();
    expect_completion(op, VSR_IO_OK);
    {
        const struct vsr_loaded *loaded = NULL;

        disk_crash(false);
        harness_open_keep(&open_case.config, true);
        CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
        CHECK(loaded->sequence == sequence + 1);
        release_lease(lease);
    }
    if (open_case.recovers) {
        memset(&txns[sequence + 1], 0, sizeof(txns[sequence + 1]));
    }
    harness_close();
}

/* Drives an open to its end over the clock, which only the waits move.
 * Returns how often `record` was issued, its times in `times`; each wait
 * shows `errno_value` in the status. */
static uint32_t open_drive(struct record record, int32_t errno_value,
                           uint64_t *times, uint32_t capacity)
{
    uint32_t issued = 0;

    for (unsigned rounds = 0; rounds < 1000; ++rounds) {
        struct vsr_io_store_status status;
        uint32_t at;

        harness_poll();
        vsr_io_store_status(h.store, &status);
        if (vsr_io_store_waiting(h.store)) {
            CHECK(status.waiting == errno_value && status.error == 0);
            CHECK(harness_prepare() == 0);
            CHECK(vsr_io_store_deadline(h.store) > h.now &&
                  vsr_io_store_deadline(h.store) != VSR_NO_DEADLINE);
            CHECK(h.io->deadlines.entries[DEADLINE_FLUSH].when ==
                  vsr_io_store_deadline(h.store));
            h.now = vsr_io_store_deadline(h.store) - 1; /* Not before. */
            harness_poll();
            CHECK(harness_prepare() == 0);
            h.now++;
            continue;
        }
        if (h.store->state == VSR_IO_STORE_READY || harness_prepare() == 0) {
            CHECK(h.store->state == VSR_IO_STORE_READY ||
                  h.store->state == VSR_IO_STORE_FAILED);
            return issued;
        }
        CHECK(h.pending_count == 1);
        at = pending_first();
        if (record_equal(record, record_of(&h.pending[at].sqe))) {
            CHECK(issued < capacity);
            times[issued++] = h.now;
        }
        harness_complete(at);
    }
    CHECK(false);
    return 0;
}

/* Each record of a creation and of a recovery, in both sync modes, fails 20
 * times with each shortage and is then let through: the open ends READY, the
 * record issued after 10 ms, then twice as long each time, up to 1 s. A
 * creation is back at its OPENAT of log.tmp each time up to the RENAMEAT,
 * and from there repeats the step; the disk model sees no block written
 * twice. */
static void test_open_shortages(void)
{
    for (uint32_t variant = 0; variant < 4; ++variant) {
        open_case_init(variant >> 1 != 0, VSR_START_RECOVER,
                       (variant & 1) != 0 ? VSR_IO_SYNC_DSYNC
                                          : VSR_IO_SYNC_FDATASYNC);
        CHECK(open_case.count >= 10);
        for (uint32_t i = 0; i < open_case.count; ++i) {
            struct record record = open_case.records[i];
            struct record creates = {VSR_IO_SQE_OPENAT, 2};
            /* Between the first two OPENATs with the two GETDENTS and the
             * RENAMEAT with the directory's FSYNC. */
            bool restarts =
                !open_case.recovers && i >= 4 && i + 2 < open_case.count;

            for (uint32_t e = 0; e < ARRAY_COUNT(shortages); ++e) {
                for (uint32_t watch = 0; watch < (restarts ? 2 : 1); ++watch) {
                    uint64_t times[32];
                    uint64_t delay = 10 * WAIT_MS;
                    uint64_t op = open_case_start(VSR_START_RECOVER);

                    disk.faults[0].record = record;
                    disk.faults[0].times = 20;
                    disk.faults[0].result = -shortages[e];
                    CHECK(open_drive(watch == 0 ? record : creates,
                                     shortages[e], times, 32) == 21);
                    for (uint32_t t = 1; t < 21; ++t) {
                        CHECK(times[t] - times[t - 1] == delay);
                        delay =
                            delay < 500 * WAIT_MS ? 2 * delay : 1000 * WAIT_MS;
                    }
                    open_case_ready(op);
                }
            }
        }
    }
}

/* STATX failing twice is issued at 0, 10 and 30 ms. The delays start over
 * after a success: the read that follows waits 10 ms again. In a creation a
 * record before the one that failed isn't that success. */
static void test_open_delays(void)
{
    struct record stat = {VSR_IO_SQE_STATX, 0};
    struct record read = {VSR_IO_SQE_READ, 0};
    struct record last = {VSR_IO_SQE_FALLOCATE, 0};
    uint64_t times[8];
    uint64_t start;
    uint64_t op;

    open_case_init(true, VSR_START_RECOVER, VSR_IO_SYNC_FDATASYNC);
    for (uint32_t i = 0; i < 2; ++i) {
        op = open_case_start(VSR_START_RECOVER);
        start = h.now;
        disk.faults[0].record = stat;
        disk.faults[1].record = read;
        disk.faults[0].times = disk.faults[1].times = 2;
        disk.faults[0].result = disk.faults[1].result = -ENOMEM;
        CHECK(open_drive(i == 0 ? stat : read, ENOMEM, times, 8) == 3);
        start += i * 30 * WAIT_MS;
        CHECK(times[0] == start && times[1] == start + 10 * WAIT_MS &&
              times[2] == start + 30 * WAIT_MS);
        open_case_ready(op);
    }
    /* The second FALLOCATE, with the first one succeeding each time. */
    open_case_init(false, VSR_START_NEW, VSR_IO_SYNC_FDATASYNC);
    last.detail = 2 * BLOCK + open_case.config.segment_bytes;
    op = open_case_start(VSR_START_NEW);
    start = h.now;
    disk.faults[0].record = last;
    disk.faults[0].times = 3;
    disk.faults[0].result = -ENOSPC;
    CHECK(open_drive(last, ENOSPC, times, 8) == 4);
    CHECK(times[0] == start && times[1] == start + 10 * WAIT_MS &&
          times[2] == start + 30 * WAIT_MS && times[3] == start + 70 * WAIT_MS);
    open_case_ready(op);
}

/* Every range a recovery reads (the superblocks, the headers, the chain and
 * the sweep, the free slot's included) fails with each media error or comes
 * back short: 3 times and the log is recovered, 4 and it is set aside. Under
 * NEW the load ends CORRUPT then, with nothing written, or refuses the log if
 * it had read the first header. */
static void test_open_unreadable(void)
{
    uint32_t ranges = 0;
    uint32_t free_ranges = 0;
    uint32_t corrupt = 0;

    open_case_init(true, VSR_START_RECOVER, VSR_IO_SYNC_FDATASYNC);
    for (uint32_t i = 0; i < open_case.count; ++i) {
        struct record record = open_case.records[i];

        if (record.opcode != VSR_IO_SQE_READ) {
            continue;
        }
        ranges++;
        free_ranges += record.detail >= slot_offset(1) ? 1 : 0;
        for (uint32_t e = 0; e < ARRAY_COUNT(media_errors) + 2; ++e) {
            int32_t result = e < ARRAY_COUNT(media_errors)    ? media_errors[e]
                             : e == ARRAY_COUNT(media_errors) ? 0
                                                              : (int32_t)BLOCK;

            for (uint32_t failures = 3; failures <= 4; ++failures) {
                uint64_t times[8];
                uint64_t op = open_case_start(VSR_START_RECOVER);
                uint32_t issued;

                disk.faults[0].record = record;
                disk.faults[0].times = failures;
                disk.faults[0].result = result;
                issued =
                    open_drive(record, result < 0 ? -result : EIO, times, 8);
                CHECK(issued == 4);
                CHECK(times[3] - times[0] == 70 * WAIT_MS);
                if (failures == 3) {
                    open_case_ready(op);
                    continue;
                }
                CHECK(h.store->state == VSR_IO_STORE_READY);
                CHECK(h.store->waiting == 0 && h.store->error == 0);
                CHECK(h.store->damaged == VSR_IO_STORE_DAMAGED_LOG);
                CHECK(h.store->aside_files == 1);
                expect_completion(op, VSR_IO_NOT_FOUND);
                expect_no_completion();
                expect_log_aside(open_case.image, open_case.disk.size);
                harness_close();
                op = open_case_start(VSR_START_NEW);
                disk.faults[0].record = record;
                disk.faults[0].times = failures;
                disk.faults[0].result = result;
                issued =
                    open_drive(record, result < 0 ? -result : EIO, times, 8);
                CHECK(h.store->state == VSR_IO_STORE_FAILED);
                CHECK(issued == 4 || issued == 0);
                expect_completion(op, issued == 4 ? VSR_IO_CORRUPT
                                                  : VSR_IO_REFUSED);
                expect_no_completion();
                corrupt += issued == 4 ? 1 : 0;
                CHECK(disk.writes == 0 && disk.exists && !disk.tmp);
                CHECK(disk.listings == 0 && disk.renames == 0);
                CHECK(memcmp(disk_image, open_case.image, sizeof(disk_image)) ==
                      0);
                harness_close();
            }
        }
    }
    CHECK(corrupt > 0);
    /* The superblocks, two headers and both slots' data. */
    CHECK(ranges >= 5 && free_ranges >= 2);
}

/* Any other error ends a recovery FAILED at once, the names and the log's
 * records as they were. test_create_failures has the creation's. */
static void test_open_errors(void)
{
    static const int32_t errors[] = {-EACCES, -EROFS, -EIO};

    open_case_init(true, VSR_START_RECOVER, VSR_IO_SYNC_FDATASYNC);
    for (uint32_t i = 0; i < open_case.count; ++i) {
        struct record record = open_case.records[i];

        for (uint32_t e = 0; e < ARRAY_COUNT(errors); ++e) {
            uint64_t times[4];
            uint64_t op;

            if (errors[e] == -EIO && record.opcode == VSR_IO_SQE_READ) {
                continue; /* An unreadable range. */
            }
            op = open_case_start(VSR_START_RECOVER);
            disk.faults[0].record = record;
            disk.faults[0].times = 1;
            disk.faults[0].result = errors[e];
            CHECK(open_drive(record, 0, times, 4) == 1);
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            CHECK(h.store->error == errors[e] && h.store->waiting == 0);
            expect_completion(op, VSR_IO_FAILED);
            expect_no_completion();
            CHECK(disk.exists && !disk.tmp);
            CHECK(memcmp(disk_image + 2 * BLOCK, open_case.image + 2 * BLOCK,
                         sizeof(disk_image) - 2 * BLOCK) == 0);
            harness_close();
        }
    }
}

/* A replica that stops while its open waits, at each record: the open ends
 * CANCELLED, a held STORE and SYNC complete, and the store closes. One that
 * stops while the record is out isn't waiting: the open goes on when it
 * succeeds. */
static void test_open_stop(void)
{
    for (uint32_t variant = 0; variant < 6; ++variant) {
        bool recovers = variant >= 4;
        bool waits = (variant & 1) == 0;
        uint32_t mode = variant >= 2 ? VSR_START_RECOVER : VSR_START_NEW;

        open_case_init(recovers, mode, VSR_IO_SYNC_FDATASYNC);
        for (uint32_t i = 0; i < open_case.count; ++i) {
            uint64_t load = open_case_start(mode);
            uint64_t store_op = 0;
            uint64_t sync_op = 0;
            uint32_t at = NONE;

            for (uint32_t n = 0; n <= i; ++n) {
                at = open_next();
                CHECK(at != NONE);
                if (n < i) {
                    harness_complete(at);
                }
                if (n == 3 && i > 3 && mode == VSR_START_RECOVER && !recovers) {
                    expect_completion(load, VSR_IO_NOT_FOUND);
                    load = 0;
                    store_op = submit(txn_append(1, 1, 50));
                    sync_op = submit_sync(1);
                }
            }
            if (!waits) {
                h.replica->stopping = 1;
                harness_complete(at);
                harness_run();
                CHECK(h.store->state == VSR_IO_STORE_READY);
                harness_close();
                continue;
            }
            harness_complete_with(at, -ENOSPC);
            harness_poll();
            CHECK(vsr_io_store_waiting(h.store));
            CHECK(h.store->waiting == ENOSPC);
            expect_no_completion();
            h.replica->stopping = 1;
            harness_poll();
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            CHECK(h.store->waiting == 0 && h.store->error == 0);
            CHECK(!vsr_io_store_waiting(h.store));
            CHECK(h.io->deadlines.entries[DEADLINE_FLUSH].when ==
                  VSR_NO_DEADLINE);
            if (load != 0) {
                expect_completion(load, VSR_IO_CANCELLED);
            }
            if (store_op != 0) {
                expect_completion(store_op, VSR_IO_FAILED);
                expect_completion(sync_op, VSR_IO_FAILED);
            }
            expect_no_completion();
            CHECK(harness_prepare() == 0);
            CHECK(vsr_io_store_close(h.store) == VSR_OK);
            CHECK(h.io->pool.internal_taken == 0);
            harness_close();
        }
    }
}

/* The anchor's clients file, from the store's side: base_resume(RETRY) makes
 * the recovery want it again after the delay, the errno being the module's. */
static void test_open_base_retry(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_id id = {0xBA5E, 1};
    uint64_t start;
    uint64_t op;
    uint32_t lease = NONE;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    (void)feed_of(id, true);
    store_run(txn_restore(2, id, 5, VSR_MEMBER_FULL));
    disk_crash(false);
    harness_open_keep(&c, true);
    op = open_load(VSR_START_RECOVER);
    harness_run();
    CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
    start = h.now;
    for (uint32_t i = 0; i < 2; ++i) {
        vsr_io_store_base_begin(h.store);
        h.replica->snapshots.error = i == 0 ? -EMFILE : -EIO;
        vsr_io_store_base_resume(h.store, VSR_IO_RETRY);
        CHECK(h.store->waiting == (i == 0 ? EMFILE : EAGAIN));
        CHECK(!vsr_io_store_base_wanted(h.store, NULL, NULL));
        harness_poll();
        h.now = vsr_io_store_deadline(h.store) - 1;
        harness_poll();
        CHECK(!vsr_io_store_base_wanted(h.store, NULL, NULL));
        h.now++;
        harness_poll();
        CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
    }
    CHECK(h.now == start + 30 * WAIT_MS);
    feed_base();
    CHECK(h.store->waiting == 0);
    harness_run();
    expect_loaded(op, VSR_IO_OK, &lease);
    release_lease(lease);
    harness_close();
}

/* Crashes during a recovery (FDATASYNC): its superblock write torn away,
 * or lost with the unflushed blocks before the flush after it, leaves
 * the older superblock, whose run the next recovery counts from again;
 * the records it read are on media by then (the flush before the
 * write). A crash losing unflushed blocks before that first flush loses
 * the records nothing acknowledged, and the next recovery finds the
 * flushed prefix. Then DSYNC: the write torn away. */
static void test_review_recovery_crash(void)
{
    struct config c = plain_config();
    const struct vsr_loaded *loaded = NULL;
    struct vsr_io_wire_superblock superblock;
    uint32_t lease = NONE;
    uint64_t op;
    uint32_t at;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(6, 4); /* 1..4 flushed, 5 and 6 written. */
    CHECK(h.store->flushed == 4 && h.store->written == 6);
    /* A process crash keeps the page cache: the instance is abandoned
     * with the unflushed blocks still dirty, and the machine goes down
     * before the recovery's first flush: 5 and 6 are gone. */
    disk_process_crash();
    harness_open_keep(&c, true);
    (void)open_load(VSR_START_RECOVER);
    (void)run_until(VSR_IO_SQE_FSYNC);
    CHECK(h.store->recovery.sequence == 6);
    disk_crash(true);
    harness_open_keep(&c, true);
    expect_recovered(&c, 4);
    CHECK(h.store->run == 2);
    harness_close();
    /* The superblock write torn away: run 3 was never on media. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(6, 6);
    disk_crash(false);
    harness_open_keep(&c, true);
    (void)open_load(VSR_START_RECOVER);
    at = run_until(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset < 2 * BLOCK && h.store->run == 2);
    disk.tear_armed = 1;
    disk.tear_blocks = 0;
    harness_complete(at);
    CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
    expect_no_completion();
    disk_crash(false);
    harness_open_keep(&c, true);
    expect_recovered(&c, 6);
    CHECK(h.store->run == 2);
    read_superblock(h.store->superblock_next == 0 ? 1 : 0, &superblock);
    CHECK(superblock.run == 2 && superblock.durable_floor == 6);
    /* Lost with the unflushed blocks before the flush after it. */
    disk_crash(false);
    harness_open_keep(&c, true);
    (void)open_load(VSR_START_RECOVER);
    at = run_until(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset < 2 * BLOCK && h.store->run == 3);
    harness_complete(at);
    CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
    disk_crash(true);
    harness_open_keep(&c, true);
    expect_recovered(&c, 6);
    CHECK(h.store->run == 3);
    /* Nothing lost: READY with run 3 on media, the next run 4. */
    expect_completion(submit(txn_append(7, 1, 50)), VSR_IO_OK);
    op = submit_sync(7);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    disk_crash(true);
    harness_open_keep(&c, true);
    CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
    CHECK(loaded->sequence == 7 && h.store->run == 4);
    release_lease(lease);
    harness_close();
    /* DSYNC: the write torn away. */
    c.sync_mode = VSR_IO_SYNC_DSYNC;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(6, 6);
    disk_crash(false);
    harness_open_keep(&c, true);
    (void)open_load(VSR_START_RECOVER);
    at = run_until(VSR_IO_SQE_WRITE);
    CHECK(h.pending[at].sqe.offset < 2 * BLOCK);
    disk.tear_armed = 1;
    disk.tear_blocks = 0;
    harness_complete(at);
    expect_no_completion();
    disk_crash(false);
    harness_open_keep(&c, true);
    expect_recovered(&c, 6);
    CHECK(h.store->run == 2);
    harness_close();
}

/* -------------------------------------------------------------------------
 * Review: tests written for the mutants the suite and the walk missed
 * ---------------------------------------------------------------------- */

/* The header CRC of `slot` made good again after an edit. */
static void image_fix_header(uint32_t slot)
{
    unsigned char *header = disk_image + slot_offset(slot);
    uint32_t length = vsr_io_get_u32(header + 24);

    vsr_io_put_u32(header + length - 4, vsr_io_crc32c(0, header, length - 4));
}

/* decisions/durable-floor: a log with an op its scan did not replay is damage.
 * Slot 0 held the ops the TRIM in slot 1 removed and was freed once the TRIM
 * was on media (a flush the store asked for, nothing acknowledged
 * durable); the TRIM's record damaged, the chain ends before it and the
 * start header's log names ops nothing holds. */
static void test_review_unreplayed_op(void)
{
    struct config c = freeing_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_id x = {0x51, 1};
    const struct txn *t;
    uint64_t sequence;
    uint64_t trim;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    sequence = fill_slot(2); /* Opened slot 1. */
    trim = ++sequence;
    store_run(txn_trim(trim, h.store->log_end - 1));
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    CHECK(h.store->durable == 0);
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    harness_run(); /* Without room the store flushes, and frees slot 0. */
    for (;;) {
        t = txn_append(++sequence, 4, 250);
        if (h.store->segments[1].used + t->bytes > c.segment_bytes) {
            break;
        }
        store_run(t);
    }
    store_run(t);
    CHECK(h.store->current == 0 && h.store->segments[0].number == 3);
    CHECK(h.store->durable == 0 && h.store->start_slot == 1);
    CHECK(txns[trim].file_offset % BLOCK == 0);
    disk_image[txns[trim].file_offset + 48] ^= 0x10; /* Its descriptor. */
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

/* decisions/freeing-floor: a base change above the media sequence that lowers
 * the base lowers the floor's base term at once. The foreign PUBLISH y, its
 * record still unwritten (DSYNC), lowers the base below client A's
 * record in slot 0, which the file does not cover: the RECLAIM that
 * follows must not free slot 0. */
static void test_review_base_lowering(void)
{
    struct config c = base_config();
    struct vsr_id a = {0xA, 1};
    struct vsr_id x = {0x51, 1};
    struct vsr_id y = {0x52, 1};
    struct vsr_io_wire_client_record wire;
    const struct vsr_loaded *loaded;
    const struct vsr_client_record *record;
    uint64_t number = 1;
    uint64_t op = 1;
    uint64_t sequence;
    uint64_t store_op;
    uint64_t load_op;
    uint32_t lease = NONE;

    c.sync_mode = VSR_IO_SYNC_DSYNC;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_clients(2, 1, &a, &number, &op, 8));
    sequence = fill_slot(3); /* Opened slot 1. */
    store_run(txn_trim(++sequence, h.store->log_end - 1));
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    CHECK(h.store->client_base == sequence - 1 &&
          h.store->client_base_floor == sequence - 1);
    CHECK(h.store->written == sequence);
    /* y covers only client B: A's record at 2 stays the log's. */
    store_op = submit(txn_publish(++sequence, y, h.store->log_end - 1));
    CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
    vsr_io_store_base_begin(h.store);
    memset(&wire, 0, sizeof(wire));
    wire.client_hi = 0xB;
    wire.client_lo = 1;
    wire.number = 1;
    wire.op = 1;
    CHECK(vsr_io_store_base_record(h.store, &wire, 300) == VSR_OK);
    vsr_io_store_base_end(h.store, y, sequence);
    vsr_io_store_base_resume(h.store, VSR_IO_OK);
    expect_completion(store_op, VSR_IO_OK);
    CHECK(h.store->client_base == 1 && h.store->written == sequence - 1);
    CHECK(h.store->client_base_pending == sequence);
    CHECK(h.store->client_base_floor == 1); /* Lowered at once. */
    expect_completion(submit_reclaim(sequence - 1), VSR_IO_OK);
    CHECK(h.store->reclaimed == sequence - 1);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    harness_run();
    CHECK(h.store->written == sequence && h.store->client_base_floor == 1);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    load_op = load_client(sequence, a);
    harness_run();
    loaded = expect_loaded(load_op, VSR_IO_OK, &lease);
    record = loaded->items;
    CHECK(loaded->count == 1 && record->request.number == 1);
    release_lease(lease);
    harness_close();
}

/* Creation writes both superblocks in one write: any result but two
 * blocks, one whole block included, fences the store, and the RECOVERY load
 * completes FAILED. */
static void test_short_superblock_create(void)
{
    static const int32_t results[] = {0, BLOCK, 2 * BLOCK - 1};

    for (uint32_t i = 0; i < ARRAY_COUNT(results); ++i) {
        struct config c = base_config();
        uint64_t op;
        uint32_t at;

        harness_open(&c);
        op = open_load(VSR_START_NEW);
        at = run_until(VSR_IO_SQE_WRITE);
        CHECK(h.pending[at].sqe.offset == 0 &&
              h.pending[at].sqe.length == 2 * BLOCK);
        harness_complete_with(at, results[i]);
        CHECK(h.store->state == VSR_IO_STORE_FAILED && h.store->error == -EIO);
        expect_completion(op, VSR_IO_FAILED);
        harness_poll();
        CHECK(harness_prepare() == 0);
        expect_no_completion();
        harness_close();
    }
}

/* Recovery's superblock write comes back short: the recovery ends FAILED,
 * with no flush or other write after it. */
static void test_short_superblock_recovery(void)
{
    static const int32_t results[] = {0, BLOCK - 1};

    for (uint32_t i = 0; i < ARRAY_COUNT(results); ++i) {
        struct config c = plain_config();
        uint64_t op;
        uint32_t at;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        plain_run(6, 6);
        disk_crash(false);
        harness_open_keep(&c, true);
        op = open_load(VSR_START_RECOVER);
        at = run_until(VSR_IO_SQE_WRITE);
        CHECK(h.store->state == VSR_IO_STORE_RECOVERING);
        CHECK(h.pending[at].sqe.offset < 2 * BLOCK &&
              h.pending[at].sqe.length == BLOCK);
        harness_complete_with(at, results[i]);
        CHECK(harness_prepare() == 0);
        CHECK(h.store->state == VSR_IO_STORE_FAILED && h.store->error == -EIO);
        expect_completion(op, VSR_IO_FAILED);
        expect_no_completion();
        harness_close();
    }
}

/* The superblock write pending fails with `result`: it goes out again after
 * the delay, into the same copy with the same bytes, and nothing counts
 * before it succeeded. Returns its new index. */
static uint32_t superblock_again(int32_t result)
{
    uint32_t at = pending_of(VSR_IO_SQE_WRITE);
    uint64_t floor = h.store->superblock_floor;
    unsigned char sent[BLOCK];
    uint64_t offset;

    CHECK(at != NONE && h.pending[at].sqe.offset < 2 * BLOCK);
    CHECK(h.pending[at].sqe.length == BLOCK);
    offset = h.pending[at].sqe.offset;
    memcpy(sent, h.pending[at].sqe.addr, BLOCK);
    harness_complete_with(at, result);
    CHECK(h.store->state == VSR_IO_STORE_READY && h.store->error == 0);
    CHECK(h.store->waiting == EIO && h.store->superblock_floor == floor);
    harness_poll();
    CHECK(harness_prepare() == 0);
    h.now += UINT64_C(10000000);
    harness_poll();
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_WRITE);
    CHECK(at != NONE && h.pending[at].sqe.offset == offset);
    CHECK(h.pending[at].sqe.length == BLOCK);
    CHECK(memcmp(sent, h.pending[at].sqe.addr, BLOCK) == 0);
    return at;
}

/* The superblock write of a growth, carrying a floor too, comes back
 * short or fails: the slot isn't counted and the floor doesn't rise until it
 * went out again, and then the STORE held for the slot has it. */
static void test_short_superblock_growth(void)
{
    static const int32_t results[] = {0, BLOCK - 1, -EIO};

    for (uint32_t i = 0; i < ARRAY_COUNT(results); ++i) {
        struct config c = plain_config();
        uint64_t sequence = 2;
        const struct txn *t;
        uint64_t op;
        uint32_t at;

        c.max_segments = 3;
        harness_open(&c);
        hold_growth(&c);
        harness_start(VSR_START_NEW);
        expect_completion(submit(txn_append(1, 4, 128)), VSR_IO_OK);
        op = submit_sync(1);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        t = fill_log(&sequence);
        allow_growth(&c);
        op = submit(t);
        CHECK(harness_prepare() == 1);
        harness_complete(pending_of(VSR_IO_SQE_FALLOCATE));
        CHECK(harness_prepare() == 1);
        CHECK(h.store->durable == 1 && h.store->superblock_floor == 0);
        at = superblock_again(results[i]);
        CHECK(h.store->slots == 2);
        expect_no_completion();
        harness_complete(at);
        CHECK(h.store->waiting == 0);
        CHECK(h.store->slots == 3 && h.store->superblock_floor == 1);
        expect_completion(op, VSR_IO_OK);
        harness_run();
        expect_no_completion();
        harness_close();
    }
}

/* The idle superblock write comes back short. The floor it carried is not
 * taken as written before the same write succeeded. */
static void test_short_superblock_idle(void)
{
    static const int32_t results[] = {0, BLOCK - 1};

    for (uint32_t i = 0; i < ARRAY_COUNT(results); ++i) {
        struct config c = base_config();
        uint64_t op;
        uint32_t at;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
        op = submit_sync(1);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        h.now = h.store->idle_deadline;
        harness_poll();
        CHECK(harness_prepare() == 1);
        at = superblock_again(results[i]);
        harness_complete(at);
        CHECK(h.store->superblock_floor == 1 && h.store->waiting == 0);
        harness_run();
        expect_quiet();
        harness_close();
    }
}

/* The superblock write that would release a freed slot comes back short
 * (O_DSYNC, where a completed one releases it at once): the slot is not free
 * until it went out again, since the superblock on disk may still name it. The
 * STORE that needs the slot waits for that. */
static void test_short_superblock_freeing(void)
{
    struct config c = freeing_config(VSR_IO_SYNC_DSYNC);
    const struct txn *t;
    uint64_t op;
    uint32_t at;

    t = freeing_setup(&c);
    CHECK(harness_prepare() == 1);
    op = submit(t);
    at = superblock_again(BLOCK - 1);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
    expect_no_completion();
    harness_complete(at);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->current == 0 && h.store->readable == t->store.sequence);
    harness_run();
    expect_no_completion();
    harness_close();
}

/* -------------------------------------------------------------------------
 * A disk that fails for now (decisions/store-waits-for-disk and
 * decisions/failed-flush-writes-again)
 * ---------------------------------------------------------------------- */

#define WAIT_MIN UINT64_C(10000000)
#define WAIT_MAX UINT64_C(1000000000)

static int32_t status_waiting(void)
{
    struct vsr_io_store_status status;

    vsr_io_store_status(h.store, &status);
    CHECK(status.waiting == h.store->waiting);
    return status.waiting;
}

static uint64_t next_delay(uint64_t delay)
{
    return delay * 2 < WAIT_MAX ? delay * 2 : WAIT_MAX;
}

/* Completes pending SQEs, preparing more, until only those of `opcode` are
 * left. The clock stays. */
static void run_but(uint8_t opcode)
{
    for (unsigned rounds = 0; rounds < 1000; ++rounds) {
        uint32_t found = NONE;

        harness_poll();
        harness_prepare();
        for (uint32_t i = 0; i < PENDING_MAX && found == NONE; ++i) {
            if (h.pending[i].state == 1 && h.pending[i].sqe.opcode != opcode) {
                found = i;
            }
        }
        if (found == NONE) {
            return;
        }
        harness_complete(found);
    }
    CHECK(false);
}

/* Rounds of a disk that goes on failing: all that is out completes, and the
 * clock moves to the next deadline. */
static void run_rounds(uint32_t rounds)
{
    for (uint32_t i = 0; i < rounds; ++i) {
        uint64_t deadline;

        harness_poll();
        harness_prepare();
        for (uint32_t at = pending_first(); at != NONE; at = pending_first()) {
            harness_complete(at);
        }
        harness_poll();
        deadline = vsr_io_store_deadline(h.store);
        if (deadline != VSR_NO_DEADLINE && deadline > h.now) {
            h.now = deadline;
        }
    }
}

/* The write `at`, alone in flight, fails `times` times with `result`: each
 * time the same bytes go out again at the same offset after a delay that
 * doubles up to a second, and never before the failed try completed. Then it
 * succeeds. */
static void write_fails(uint32_t at, int32_t result, uint32_t times)
{
    static unsigned char sent[DISK_BYTES];
    struct vsr_io_sqe first = h.pending[at].sqe;
    uint64_t delay = WAIT_MIN;

    CHECK(h.pending_count == 1 && first.opcode == VSR_IO_SQE_WRITE);
    memcpy(sent, first.addr, first.length);
    for (uint32_t i = 0; i < times; ++i) {
        h.now += 1000; /* However long the try takes. */
        harness_poll();
        CHECK(harness_prepare() == 0);
        harness_complete_with(at, result < 0 ? result
                                             : (int32_t)first.length - result);
        CHECK(status_waiting() == (result < 0 ? -result : EIO));
        CHECK(h.store->state == VSR_IO_STORE_READY && h.store->error == 0);
        harness_poll();
        CHECK(harness_prepare() == 0);
        CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) <= h.now + delay);
        h.now += delay - 1;
        harness_poll();
        CHECK(harness_prepare() == 0);
        h.now += 1;
        harness_poll();
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_WRITE);
        CHECK(at != NONE && h.pending[at].sqe.offset == first.offset);
        CHECK(h.pending[at].sqe.length == first.length);
        CHECK(memcmp(h.pending[at].sqe.addr, sent, first.length) == 0);
        CHECK(status_waiting() != 0); /* Until it succeeds. */
        delay = next_delay(delay);
    }
    harness_complete(at);
    CHECK(status_waiting() == 0);
}

/* A script of STOREs, each with its SYNC, over two slots, the idle superblock
 * write after each. The first write at file offset `offset` after the creation
 * fails `times` times with `result`, 0 of them for none. */
static void retry_script(const struct config *c, uint64_t offset,
                         int32_t result, uint32_t times)
{
    uint64_t last = 0;

    harness_open(c);
    harness_start(VSR_START_NEW);
    for (uint64_t sequence = 1; last == 0 || sequence <= last; ++sequence) {
        uint64_t op = submit(sequence == 1 ? txn_identity(1, VSR_MEMBER_FULL)
                                           : txn_append(sequence, 4, 128));
        uint64_t sync_op = submit_sync(sequence);

        for (uint32_t pass = 0; pass < 2; ++pass) {
            if (times != 0) {
                run_except(offset);
            }
            if (times != 0 && h.pending_count == 1) {
                write_fails(pending_of(VSR_IO_SQE_WRITE), result, times);
                times = 0;
            }
            harness_run();
            if (pass == 0) {
                expect_completion(op, VSR_IO_OK);
                expect_completion(sync_op, VSR_IO_OK);
                CHECK(h.store->idle_deadline != VSR_NO_DEADLINE);
                h.now = h.store->idle_deadline;
            }
            expect_no_completion();
        }
        snapshot_take();
        if (last == 0 && h.store->current == 1) {
            last = sequence + 1;
        }
    }
    CHECK(times == 0 && status_waiting() == 0 && h.store->error == 0);
    CHECK(disk.writes > 0);
}

/* A record write, a segment's header write and a superblock write that fail
 * are made again until they succeed: the disk is then what it would have been,
 * every op completed once, OK, and the log recovers. ENOBUFS is waited out
 * like ENOMEM: both are of the engine's shortage list
 * (decisions/errno-classes). */
static void test_write_again(void)
{
    static const int32_t results[] = {-ENOSPC, -EIO, -ENOMEM, -ENOBUFS, 8};
    static unsigned char expected[DISK_BYTES];

    for (uint32_t variant = 0; variant < 30; ++variant) {
        struct config c = plain_config();
        int32_t result = results[variant % 5];
        uint32_t kind = variant / 5 % 3;
        uint64_t offset;
        uint64_t size;
        uint32_t start = starts;

        c.sync_mode = variant < 15 ? VSR_IO_SYNC_FDATASYNC : VSR_IO_SYNC_DSYNC;
        harness_open(&c);
        offset = kind == 0   ? slot_offset(0) + h.header_bytes
                 : kind == 1 ? slot_offset(1)
                             : 0;
        starts = start; /* The generation is the same in both runs. */
        retry_script(&c, offset, 0, 0);
        memcpy(expected, disk_image, sizeof(expected));
        size = disk.size;
        harness_close();
        starts = start;
        retry_script(&c, offset, result, 12);
        CHECK(disk.failed_writes == 12);
        CHECK(disk.size == size &&
              memcmp(expected, disk_image, sizeof(expected)) == 0);
        expect_recovered(&c, h.store->readable);
        harness_close();
    }
}

/* The write of two blocks, the first of the log's records, fails twelve times
 * with ENOSPC while STOREs and a SYNC wait: no block of another write goes out
 * before it did, and the delays add up as they should. */
static void test_write_order(void)
{
    struct config c = base_config();
    uint64_t start;
    uint64_t sync_op;
    uint32_t first;

    c.inflight_writes = 4;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 4, 128)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    first = pending_of(VSR_IO_SQE_WRITE);
    CHECK(h.pending[first].sqe.length == 2 * BLOCK);
    expect_completion(submit(txn_append(2, 1, 50)), VSR_IO_OK);
    CHECK(harness_prepare() == 1); /* Both writes are out. */
    sync_op = submit_sync(2);
    harness_complete_with(first, -ENOSPC);
    CHECK(status_waiting() == ENOSPC);
    /* A third is packed, and waits its turn. */
    expect_completion(submit(txn_append(3, 1, 50)), VSR_IO_OK);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(status_waiting() == ENOSPC && h.store->written == 0);
    start = h.now;
    harness_poll();
    CHECK(harness_prepare() == 0);
    h.now += WAIT_MIN;
    harness_poll();
    CHECK(harness_prepare() == 1);
    CHECK(harness_prepare() == 0); /* The third goes after it. */
    write_fails(pending_of(VSR_IO_SQE_WRITE), -ENOSPC, 0);
    CHECK(h.now == start + WAIT_MIN && h.store->written == 2);
    harness_run();
    expect_completion(sync_op, VSR_IO_OK);
    expect_no_completion();
    /* The delays started over. */
    expect_completion(submit(txn_append(4, 1, 50)), VSR_IO_OK);
    CHECK(harness_prepare() == 1);
    write_fails(pending_of(VSR_IO_SQE_WRITE), -EIO, 3);
    harness_close();
}

/* A flush fails with two writes out: none is issued before both completed,
 * then everything since the last good flush is written again before the next
 * one, and no SYNC completes before that succeeded. The disk drops what the
 * failed flush was to cover. A crash at any point recovers what a SYNC
 * acknowledged. */
static void test_flush_again(void)
{
    for (uint32_t stop = 0; stop < 6; ++stop) {
        struct config c = base_config();
        uint64_t sync_op;
        uint64_t first;
        uint32_t flush;
        uint32_t third;
        uint32_t fourth;
        uint32_t at;

        c.inflight_writes = 3;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        sync_op = submit_sync(1);
        harness_run();
        expect_completion(sync_op, VSR_IO_OK);
        store_run(txn_append(2, 1, 50));
        first = txns[2].file_offset / BLOCK * BLOCK;
        sync_op = submit_sync(2);
        harness_poll();
        CHECK(harness_prepare() == 1);
        flush = pending_of(VSR_IO_SQE_FSYNC);
        expect_completion(submit(txn_append(3, 1, 50)), VSR_IO_OK);
        CHECK(harness_prepare() == 1);
        third = pending_of(VSR_IO_SQE_WRITE);
        expect_completion(submit(txn_append(4, 1, 50)), VSR_IO_OK);
        CHECK(harness_prepare() == 1);
        fourth = pending_last_of(VSR_IO_SQE_WRITE);
        if (fourth == third) {
            third = pending_of(VSR_IO_SQE_WRITE);
        }
        harness_complete_with(flush, -EIO);
        CHECK(status_waiting() == EIO && h.store->error == 0);
        CHECK(h.store->written == 1);
        expect_completion(submit(txn_append(5, 1, 50)), VSR_IO_OK);
        snapshot_take();
        for (uint32_t i = 0; i < 2; ++i) {
            h.now += 2 * WAIT_MAX;
            harness_poll();
            CHECK(harness_prepare() == 0);
            if (stop >= 1 + i) {
                harness_complete(i == 0 ? third : fourth);
                CHECK(h.store->written == 1);
            }
        }
        if (stop >= 3) {
            harness_poll();
            CHECK(harness_prepare() == 1);
            at = pending_of(VSR_IO_SQE_WRITE);
            CHECK(at != NONE && h.pending[at].sqe.offset == first);
            CHECK(h.pending[at].sqe.length == 4 * BLOCK);
            harness_complete(at);
            CHECK(h.store->written == 5 && status_waiting() == EIO);
        }
        expect_no_completion();
        if (stop >= 4) {
            harness_poll();
            CHECK(harness_prepare() == 1);
            at = pending_of(VSR_IO_SQE_FSYNC);
            CHECK(at != NONE);
            expect_no_completion();
            if (stop >= 5) {
                harness_complete(at);
                CHECK(status_waiting() == 0 && h.store->flushed == 5);
                expect_completion(sync_op, VSR_IO_OK);
                expect_no_completion();
            }
        }
        /* Every block no flush covered is lost. */
        for (uint64_t sequence = 1; sequence < 5; ++sequence) {
            CHECK(txns[sequence].bytes <= BLOCK);
        }
        disk_crash(true);
        if (stop >= 5) {
            expect_recovered(&c, 5);
        } else {
            const struct vsr_loaded *loaded = NULL;
            uint32_t lease = NONE;

            harness_open_keep(&c, true);
            CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
                  VSR_IO_OK);
            CHECK(loaded->sequence == 1);
            release_lease(lease);
        }
        harness_close();
    }
}

/* Flushes that fail in a row wait longer each time, though every write between
 * them succeeds, and each has everything written again. */
static void test_flush_delays(void)
{
    struct config c = base_config();
    uint64_t delay = WAIT_MIN;
    uint64_t sync_op;
    uint32_t writes;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 1, 50)), VSR_IO_OK);
    sync_op = submit_sync(1);
    run_but(VSR_IO_SQE_FSYNC);
    writes = disk.writes;
    for (uint32_t i = 0; i < 10; ++i) {
        uint64_t failed = h.now;

        harness_complete_with(pending_of(VSR_IO_SQE_FSYNC), -ENOSPC);
        CHECK(status_waiting() == ENOSPC);
        harness_poll();
        CHECK(harness_prepare() == 0);
        h.now = failed + delay - 1;
        harness_poll();
        CHECK(harness_prepare() == 0);
        h.now = failed + delay;
        run_but(VSR_IO_SQE_FSYNC);
        CHECK(pending_of(VSR_IO_SQE_FSYNC) != NONE);
        CHECK(disk.writes == writes + i + 1);
        CHECK(status_waiting() == ENOSPC);
        expect_no_completion();
        delay = next_delay(delay);
    }
    CHECK(delay == WAIT_MAX);
    harness_complete(pending_of(VSR_IO_SQE_FSYNC));
    CHECK(status_waiting() == 0);
    expect_completion(sync_op, VSR_IO_OK);
    harness_close();
}

/* The entry of transaction `sequence`, one per record from op 1 on at
 * transaction 1, reads back; whether the disk was read. */
static bool load_one(uint64_t sequence)
{
    const struct vsr_loaded *loaded;
    uint32_t reads = disk.reads;
    uint32_t lease = NONE;
    uint64_t op = load_log(h.store->readable, sequence, sequence + 1, 1,
                           limits.message_bytes);

    run_but(0);
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    check_entry(loaded->items, &txns[sequence], 0);
    release_lease(lease);
    return disk.reads > reads;
}

/* The flush that was to free a slot fails: the disk may have lost the
 * superblock that names the new start segment, so the slot waits for that
 * superblock to be written again, where it was, and flushed. Meanwhile a crash
 * finds the older superblock and the log whole. */
static void test_freeing_flush_again(void)
{
    for (uint32_t crash = 0; crash < 2; ++crash) {
        struct config c = freeing_config(VSR_IO_SYNC_FDATASYNC);
        const struct txn *t = freeing_setup(&c);
        uint64_t superblock_at;
        uint64_t op;
        uint32_t at;

        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_WRITE);
        superblock_at = h.pending[at].sqe.offset;
        CHECK(superblock_at < 2 * BLOCK);
        harness_complete(at);
        op = submit(t);
        CHECK(harness_prepare() == 1);
        harness_complete_with(pending_of(VSR_IO_SQE_FSYNC), -EIO);
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
        CHECK(h.store->stores_count == 1);
        if (crash != 0) {
            disk_crash(true);
            harness_open_keep(&c, true);
            (void)open_load(VSR_START_RECOVER);
            harness_run();
            if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
                feed_base();
                harness_run();
            }
            CHECK(h.store->state == VSR_IO_STORE_READY);
            CHECK(h.store->damaged == VSR_IO_STORE_NOT_DAMAGED);
            CHECK(h.store->segments[0].number == 1);
            harness_close();
            continue;
        }
        harness_poll();
        h.now = vsr_io_store_deadline(h.store);
        run_but(VSR_IO_SQE_FSYNC);
        CHECK(disk.dirty[superblock_at / BLOCK] != 0);
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FLUSHING);
        expect_no_completion();
        harness_run();
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->current == 0);
        harness_close();
    }
}

/* While no flush succeeds, the ring goes round no further than the last good
 * one: a STORE that would overwrite a byte no flush covered is held, what no
 * flush covered is read from the ring and the rest from the disk. The failed
 * flushes go on until the ring is full to its last byte, and what is written
 * again is cut into writes no longer than others. Then all of it reaches the
 * media. */
static void test_flush_ring(void)
{
    for (uint32_t variant = 0; variant < 4; ++variant) {
        bool early = (variant & 2) != 0;
        struct config c = base_config();
        struct vsr_io_store *store;
        uint64_t sequence = 1;
        uint64_t flushed;
        uint64_t held = 0;
        uint64_t limit;
        uint32_t cold = 0;
        uint32_t at;

        c.segment_bytes *= 4;
        c.flush_interval_ns = INTERVAL;
        if ((variant & 1) != 0) {
            c.durability = VSR_REPLICATED;
            c.identity.durability = VSR_REPLICATED;
        }
        harness_open(&c);
        harness_start(VSR_START_NEW);
        store = h.store;
        while (store->head <
               (early ? h.header_bytes + 2 * BLOCK : 2 * store->ring_size)) {
            expect_completion(submit(txn_append(sequence++, 1, 50)), VSR_IO_OK);
            harness_run(); /* The store flushes by itself... */
        }
        if (early) {
            store->flush_own = 1; /* ...once half the ring is unflushed. */
            harness_run();
        }
        CHECK(disk.flushes > 0 && store->current == 0);
        flushed = store->flushed;
        CHECK(flushed > 0);
        disk.fail_opcode = VSR_IO_SQE_FSYNC;
        disk.fail_times = UINT32_MAX;
        disk.fail_result = -EIO;
        while (store->stores_count == 0) {
            held = submit(txn_append(sequence++, 1, 50));
            run_rounds(4); /* Past a hold that the rewrites end. */
            if (store->stores_count == 0) {
                expect_completion(held, VSR_IO_OK);
            }
            CHECK(store->head - store->flushed_floor <= store->ring_size);
        }
        run_rounds(8);
        expect_no_completion();
        CHECK(store->flushed == flushed && status_waiting() == EIO);
        CHECK(store->current == 0 && store->readable == sequence - 2);
        CHECK(store->head - store->flushed_floor == store->ring_size);
        for (uint64_t op = 1; op <= store->readable; ++op) {
            bool read = load_one(op);

            CHECK(!read || op <= flushed);
            cold += read ? 1 : 0;
        }
        CHECK(cold > 0);
        /* No write is longer than the hold allows. When the oldest bytes of
         * the ring are the segment's first not flushed, they are records: its
         * header was flushed and left the ring. */
        limit = (c.write_behind_bytes + h.max_record + BLOCK) / BLOCK * BLOCK;
        CHECK(store->ring_size > 2 * limit);
        for (run_but(VSR_IO_SQE_FSYNC); h.pending_count == 0;
             run_but(VSR_IO_SQE_FSYNC)) {
            h.now = vsr_io_store_deadline(store);
        }
        if (early) {
            /* A load of ops 1 to 4: the first left the ring. The third is
             * written, but the flush that fails takes it from the disk
             * before the read is served. */
            const struct vsr_loaded *loaded;
            uint32_t lease = NONE;
            uint64_t op =
                load_log(store->readable, 1, 5, 4, limits.message_bytes);

            CHECK(store->written == store->readable && flushed == 2);
            CHECK(harness_prepare() == 1);
            harness_complete(pending_of(VSR_IO_SQE_FSYNC));
            harness_complete(pending_of(VSR_IO_SQE_READ));
            loaded = expect_loaded(op, VSR_IO_OK, &lease);
            CHECK(loaded->count == 2 && loaded->next == 3);
            release_lease(lease);
        } else {
            harness_complete(pending_of(VSR_IO_SQE_FSYNC));
        }
        harness_poll();
        h.now = vsr_io_store_deadline(store);
        harness_poll();
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_WRITE);
        CHECK(at != NONE && h.pending[at].sqe.length <= limit);
        CHECK(!early || h.pending[at].sqe.length == limit);
        harness_complete(at);
        CHECK(!early || store->written == flushed); /* Its last is to come. */
        disk.fail_times = 0;
        harness_run();
        expect_completion(held, VSR_IO_OK);
        CHECK(status_waiting() == 0);
        while (store->head < 5 * store->ring_size) {
            expect_completion(submit(txn_append(sequence++, 1, 50)), VSR_IO_OK);
            harness_run();
        }
        CHECK(load_one(1) && load_one(flushed + 1));
        harness_close();
    }
}

/* With the disk failing, a store of either mode packs nothing once more than
 * write_behind_bytes are unwritten, and goes on when it works. */
static void test_write_behind_failing(void)
{
    for (uint32_t variant = 0; variant < 8; ++variant) {
        bool fails_flush = (variant & 4) != 0;
        struct config c = base_config();
        struct vsr_io_store_status status;
        uint64_t sequence = 1;
        uint64_t unwritten;
        uint64_t readable;
        uint64_t held = 0;
        uint64_t last;

        if (variant == 5 || variant == 7) {
            continue; /* O_DSYNC flushes nothing. */
        }
        c.sync_mode =
            (variant & 1) != 0 ? VSR_IO_SYNC_DSYNC : VSR_IO_SYNC_FDATASYNC;
        if ((variant & 2) != 0) {
            c.durability = VSR_REPLICATED;
            c.identity.durability = VSR_REPLICATED;
        }
        c.flush_interval_ns = INTERVAL;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        disk.fail_opcode = fails_flush ? VSR_IO_SQE_FSYNC : VSR_IO_SQE_WRITE;
        disk.fail_times = UINT32_MAX;
        disk.fail_result = -ENOSPC;
        while (h.store->stores_count == 0) {
            vsr_io_store_status(h.store, &status);
            unwritten = status.unwritten_bytes;
            held = submit(txn_append(sequence++, 2, 200));
            CHECK(h.store->stores_count != 0 ||
                  unwritten <= c.write_behind_bytes);
            run_rounds(4);
            if (h.store->stores_count == 0) {
                expect_completion(held, VSR_IO_OK);
            }
            CHECK(sequence < 256);
        }
        readable = h.store->readable;
        CHECK(readable == sequence - 2 && readable > 1);
        last = submit(txn_append(sequence, 1, 50));
        run_rounds(20);
        expect_no_completion();
        CHECK(h.store->readable == readable && status_waiting() == ENOSPC);
        CHECK(h.store->error == 0);
        disk.fail_times = 0;
        harness_run();
        expect_completion(held, VSR_IO_OK);
        expect_completion(last, VSR_IO_OK);
        expect_no_completion();
        CHECK(h.store->written == sequence && status_waiting() == 0);
        harness_close();
    }
}

/* A third slot is to be had. The block more per slot is the room for
 * growth_setup's small record. */
static struct config growth_config(void)
{
    struct config c = freeing_config(VSR_IO_SYNC_FDATASYNC);

    c.max_segments = 3;
    c.segment_bytes += BLOCK;
    return c;
}

/* The log in two slots, slot 1 with no room for the transaction returned.
 * Slot 0 is needed by no revision from *published on, which is on media; only
 * the RECLAIM is missing. A small record before the one returned is packed
 * and not written. */
static const struct txn *growth_setup(const struct config *c,
                                      uint64_t *published)
{
    const struct txn *t = freeing_fill(c, published);
    uint64_t sequence = t->store.sequence;

    expect_completion(submit(txn_append(sequence, 1, 8)), VSR_IO_OK);
    CHECK(h.store->current == 1);
    allow_growth(c);
    return txn_append(sequence + 1, 4, 250);
}

/* A growth that fails with ENOSPC holds the STORE that needs the slot and
 * nothing else: writes, flushes and loads go on. */
static void test_growth_again(void)
{
    struct config c = growth_config();
    const struct vsr_loaded *loaded;
    const struct txn *t;
    uint64_t delay = WAIT_MIN;
    uint64_t published;
    uint64_t store_op;
    uint64_t op;
    uint32_t lease = NONE;

    t = growth_setup(&c, &published);
    store_op = submit(t);
    CHECK(h.store->stores_count == 1);
    CHECK(harness_prepare() == 2);
    for (uint32_t i = 0; i < 5; ++i) {
        uint32_t at = pending_of(VSR_IO_SQE_FALLOCATE);

        CHECK(at != NONE && h.pending[at].sqe.offset == slot_offset(2) &&
              h.pending[at].sqe.length == c.segment_bytes);
        harness_complete_with(at, -ENOSPC);
        CHECK(status_waiting() == ENOSPC && h.store->error == 0);
        harness_poll();
        CHECK(pending_of(VSR_IO_SQE_FALLOCATE) == NONE);
        if (i == 0) {
            op = submit_sync(t->store.sequence - 1);
            h.now += delay - 1;
            run_but(VSR_IO_SQE_FALLOCATE); /* The write and the flush. */
            CHECK(h.pending_count == 0);
            expect_completion(op, VSR_IO_OK);
            op = load_log(h.store->readable, h.store->log_end - 1,
                          h.store->log_end, 1, limits.message_bytes);
            loaded = expect_loaded(op, VSR_IO_OK, &lease);
            check_entry(loaded->items, &txns[t->store.sequence - 1], 0);
            release_lease(lease);
            h.now -= delay - 1;
        }
        h.now += delay - 1;
        run_but(VSR_IO_SQE_FALLOCATE); /* The idle superblock write. */
        CHECK(h.pending_count == 0);
        h.now += 1;
        harness_poll();
        CHECK(harness_prepare() == 1);
        expect_no_completion();
        delay = next_delay(delay);
    }
    harness_run();
    expect_completion(store_op, VSR_IO_OK);
    CHECK(h.store->slots == 3 && h.store->current == 2);
    CHECK(status_waiting() == 0 && disk.fallocates == 3);
    harness_close();
}

/* Slots that free while the growth waits, or while its FALLOCATE is out, take
 * the STORE; with the room they give, nothing asks for the growth again. */
static void test_growth_dropped(void)
{
    struct vsr_id client = {0xC, 1};
    struct vsr_id x = {0x51, 1};

    for (uint32_t variant = 0; variant < 3; ++variant) {
        struct config c = freeing_config(VSR_IO_SYNC_FDATASYNC);
        const struct txn *t;
        uint64_t header_bytes;
        uint64_t max_record;
        uint64_t published;
        uint64_t sequence = 2;
        uint64_t last;
        uint64_t store_op;

        /* One slot takes an entry and the reserve. */
        c.segments = 3;
        c.max_segments = 4;
        derive(&header_bytes, &max_record);
        c.segment_bytes = round_up(header_bytes + 14 * max_record, BLOCK);
        harness_open(&c);
        hold_growth(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        sequence = fill_slot(sequence);
        store_run(txn_trim(++sequence, h.store->log_end - 1));
        sequence = fill_slot(++sequence);
        CHECK(h.store->current == 2);
        last = h.store->log_end - 1;
        ++sequence;
        store_run(txn_clients(sequence, 1, &client, &sequence, &last, 16));
        store_run(txn_trim(++sequence, last));
        harness_capture(x);
        published = ++sequence;
        store_run(txn_publish(published, x, last));
        store_op = submit_sync(published);
        harness_run();
        expect_completion(store_op, VSR_IO_OK);
        for (;;) { /* Records that owe no result. */
            ++sequence;
            t = txn_clients(sequence, 1, &client, &sequence, &last, 64);
            if (h.store->segments[2].used + t->bytes > c.segment_bytes) {
                break;
            }
            store_run(t);
        }
        allow_growth(&c);
        store_op = submit(t);
        run_but(VSR_IO_SQE_FALLOCATE);
        harness_complete_with(pending_of(VSR_IO_SQE_FALLOCATE), -ENOSPC);
        harness_poll();
        if (variant != 0) {
            h.now += WAIT_MIN;
            run_but(VSR_IO_SQE_FALLOCATE);
            CHECK(h.pending_count == 1);
        }
        CHECK(status_waiting() == ENOSPC);
        expect_completion(submit_reclaim(published), VSR_IO_OK);
        run_but(VSR_IO_SQE_FALLOCATE);
        expect_completion(store_op, VSR_IO_OK);
        CHECK(h.store->current == 0);
        if (variant == 1) {
            harness_complete_with(pending_of(VSR_IO_SQE_FALLOCATE), -ENOSPC);
        } else if (variant == 2) {
            harness_complete(pending_of(VSR_IO_SQE_FALLOCATE));
        }
        CHECK(status_waiting() == 0);
        run_rounds(10);
        CHECK(h.store->growth == 0 && h.pending_count == 0);
        CHECK(h.store->slots == (variant == 2 ? 4 : 3));
        harness_close();
    }
}

/* Every slot in use and no more to be had: a STORE waits while a running
 * capture, or a queued load, keeps a slot no revision needs, and has it when
 * that ends. With nothing under way it completes FAILED. */
static void test_store_waits_for_slot(void)
{
    struct vsr_id x = {0x51, 1};

    for (uint32_t variant = 0; variant < 3; ++variant) {
        struct config c = freeing_config(VSR_IO_SYNC_FDATASYNC);
        struct vsr_io_client_snapshot out[4];
        uint64_t sequence;
        uint64_t op;

        if (variant == 1) {
            /* The first records of slot 0 have left the ring. */
            c.cache_bytes -= 8 * c.segment_bytes;
            c.segment_bytes += 8 * BLOCK;
        }
        sequence = media_setup(&c);
        harness_capture(x);
        store_run(txn_publish(++sequence, x, h.store->log_end - 1));
        if (variant == 0) {
            /* The next checkpoint's capture: client 0xC's record is in
             * slot 0. */
            CHECK(vsr_io_store_snapshot_clients(h.store, out, 4) == 1);
            CHECK(h.store->capture_floor == 2);
        } else if (variant == 1) {
            (void)load_log(h.store->readable, 1, 2, 1, limits.message_bytes);
        }
        op = submit(txn_trim(++sequence, h.store->log_end - 1));
        run_but(VSR_IO_SQE_READ);
        expect_completion(op, VSR_IO_OK);
        op = submit_sync(sequence);
        run_but(VSR_IO_SQE_READ);
        expect_completion(op, VSR_IO_OK);
        if (variant != 2) {
            expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        }
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
        for (;;) {
            op = submit(txn_append(++sequence, 4, 250));
            run_but(VSR_IO_SQE_READ);
            if (h.store->readable != sequence) {
                break;
            }
            expect_completion(op, VSR_IO_OK);
        }
        if (variant == 2) {
            expect_completion(op, VSR_IO_FAILED);
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            harness_close();
            continue;
        }
        h.now += UINT64_C(60000000000);
        run_but(VSR_IO_SQE_READ);
        expect_no_completion();
        CHECK(h.store->stores_count == 1 && status_waiting() == 0);
        if (variant == 0) {
            vsr_io_store_capture_end(h.store, x, h.store->readable);
        } else {
            struct vsr_io_completion completion;

            CHECK(h.pending_count == 1 && h.store->loads_count == 1);
            harness_complete(pending_of(VSR_IO_SQE_READ));
            CHECK(next_completion(&completion));
            CHECK(completion.status == VSR_IO_OK && completion.lease != NONE);
            release_lease(completion.lease);
        }
        /* At once: nothing else may come. */
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->current == 0 && h.store->slots == 2);
        harness_close();
    }
}

/* The status names the write path's errno before the growth's. */
static void test_waiting_order(void)
{
    struct config c = growth_config();
    uint64_t published;
    uint64_t store_op;

    store_op = submit(growth_setup(&c, &published));
    CHECK(harness_prepare() == 2);
    h.store->status_changed = 0;
    harness_complete_with(pending_of(VSR_IO_SQE_FALLOCATE), -ENOSPC);
    CHECK(status_waiting() == ENOSPC && h.store->status_changed == 1);
    h.store->status_changed = 0;
    harness_complete_with(pending_of(VSR_IO_SQE_WRITE), -EIO);
    CHECK(status_waiting() == EIO && h.store->status_changed == 1);
    harness_poll();
    h.now += WAIT_MIN;
    harness_poll();
    CHECK(harness_prepare() == 2);
    h.store->status_changed = 0;
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(status_waiting() == ENOSPC && h.store->status_changed == 1);
    h.store->status_changed = 0;
    harness_complete_with(pending_of(VSR_IO_SQE_FALLOCATE), -ENOSPC);
    CHECK(h.store->status_changed == 0); /* Nothing new. */
    harness_run();
    CHECK(status_waiting() == 0 && h.store->status_changed == 1);
    expect_completion(store_op, VSR_IO_OK);
    harness_close();
}

/* Every pending SQE of `opcode` ends with `result`. */
static void fail_all(uint8_t opcode, int32_t result)
{
    CHECK(pending_of(opcode) != NONE);
    for (uint32_t at = pending_of(opcode); at != NONE;
         at = pending_of(opcode)) {
        harness_complete_with(at, result);
    }
}

/* A replica that stops sits out no delay: what failed is tried once more, at
 * once, and the store fails when that does. When it works the store writes
 * what is left. */
static void test_stop_last_try(void)
{
    for (uint32_t variant = 0; variant < 6; ++variant) {
        static const uint8_t opcodes[] = {VSR_IO_SQE_WRITE, VSR_IO_SQE_FSYNC,
                                          VSR_IO_SQE_FALLOCATE};
        uint8_t opcode = opcodes[variant / 2];
        bool works = variant % 2 != 0;
        struct config c = growth_config();
        const struct txn *t;
        uint64_t published;
        uint64_t store_op;
        uint64_t sync_op;

        t = growth_setup(&c, &published);
        store_op = submit(t);
        sync_op = submit_sync(t->store.sequence);
        if (opcode == VSR_IO_SQE_FSYNC) {
            /* One the store wants itself: the SYNC's needs the STORE. */
            h.store->flush_own = 1;
        }
        run_but(opcode);
        if (opcode == VSR_IO_SQE_FSYNC) {
            expect_completion(store_op, VSR_IO_OK); /* The growth worked. */
        }
        for (uint32_t i = 0; i < 3; ++i) {
            fail_all(opcode, -ENOSPC);
            CHECK(h.store->state == VSR_IO_STORE_READY);
            harness_poll();
            h.now = h.store
                        ->waits[opcode == VSR_IO_SQE_FALLOCATE
                                    ? VSR_IO_STORE_WAIT_GROWTH
                                    : VSR_IO_STORE_WAIT_WRITE]
                        .deadline;
            run_but(opcode);
        }
        fail_all(opcode, -ENOSPC);
        harness_poll();
        CHECK(pending_of(opcode) == NONE && status_waiting() == ENOSPC);
        h.replica->stopping = 1;
        run_but(opcode); /* At the same time. */
        CHECK(pending_of(opcode) != NONE);
        expect_no_completion();
        if (works) {
            harness_run();
            CHECK(h.store->state == VSR_IO_STORE_READY);
            if (opcode != VSR_IO_SQE_FSYNC) {
                expect_completion(store_op, VSR_IO_OK);
            }
            expect_completion(sync_op, VSR_IO_OK);
            CHECK(status_waiting() == 0 && h.store->error == 0);
        } else {
            fail_all(opcode, -ENOSPC);
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            CHECK(h.store->error == -ENOSPC && status_waiting() == 0);
            if (opcode != VSR_IO_SQE_FSYNC) {
                expect_completion(store_op, VSR_IO_FAILED);
            }
            expect_completion(sync_op, VSR_IO_FAILED);
            harness_run();
            CHECK(h.pending_count == 0);
        }
        expect_no_completion();
        CHECK(vsr_io_store_close(h.store) == VSR_OK);
        harness_close();
    }
}

/* A log without room, and no STORE held or to come: nothing but the end of what
 * kept slot 0 past its RECLAIM frees it, and then there is room again. Kept by
 * a cold read that is out, by a capture that reads the log, and, under
 * FDATASYNC, by the flush that nobody else asks for (decisions/freeing-floor,
 * decisions/log-room). */
static void test_slot_frees_alone(void)
{
    enum { COLD_READ, CAPTURE, FLUSH, VARIANTS };
    struct vsr_id x = {0x51, 1};

    for (uint32_t run = 0; run < 4 * VARIANTS; ++run) {
        const uint32_t variant = run / 4;
        const bool replicated = (run & 2) != 0;
        struct config c = room_config();
        struct vsr_io_client_snapshot out[4];
        uint64_t sequence;
        uint64_t op;

        c.sync_mode = run % 2 == 0 ? VSR_IO_SYNC_FDATASYNC : VSR_IO_SYNC_DSYNC;
        if (replicated) {
            c.durability = VSR_REPLICATED;
            c.identity.durability = VSR_REPLICATED;
        }
        if (variant == FLUSH && c.sync_mode == VSR_IO_SYNC_DSYNC) {
            continue; /* Written is on media. */
        }
        c.segment_bytes = 60416; /* The smallest log of two slots. */
        c.segments = c.max_segments = 2;
        sequence = media_setup(&c);
        harness_capture(x);
        store_run(txn_publish(++sequence, x, h.store->log_end - 1));
        if (variant == COLD_READ) {
            (void)load_log(h.store->readable, 1, 2, 1, limits.message_bytes);
        } else if (variant == CAPTURE) {
            /* Client 0xC's record is in slot 0. */
            CHECK(vsr_io_store_snapshot_clients(h.store, out, 4) == 1);
        }
        op = submit(txn_trim(++sequence, h.store->log_end - 1));
        do { /* Records that no checkpoint has kept room for. */
            run_but(VSR_IO_SQE_READ);
            expect_completion(op, VSR_IO_OK);
            op = submit(txn_hard(++sequence, VSR_MEMBER_FULL));
        } while (vsr_io_store_entry_room(h.store) > 0);
        run_but(VSR_IO_SQE_READ);
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->current == 1 && h.store->stores_count == 0);
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);

        if (variant == FLUSH) {
            store_run(txn_hard(++sequence, VSR_MEMBER_FULL));
            CHECK(h.store->written == sequence);
            CHECK(h.store->flushed < sequence);
        } else if (replicated) { /* Ordinary writes flush on the interval. */
            for (uint32_t i = 0; i < 2; ++i) {
                h.now += UINT64_C(100000000); /* flush_interval_ns is 0. */
                run_but(VSR_IO_SQE_READ);
            }
            CHECK(vsr_io_store_media(h.store, sequence) == VSR_IO_OK);
        } else {
            op = submit_sync(sequence);
            run_but(VSR_IO_SQE_READ);
            expect_completion(op, VSR_IO_OK);
        }
        disk.flushes = 0;
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        run_but(VSR_IO_SQE_READ);
        if (variant != FLUSH) {
            h.now += UINT64_C(60000000000);
            run_but(VSR_IO_SQE_READ);
            CHECK(vsr_io_store_entry_room(h.store) == 0);
            CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
        }
        if (variant == COLD_READ) {
            struct vsr_io_completion completion;

            CHECK(h.pending_count == 1 && h.store->loads_count == 1);
            harness_complete(pending_of(VSR_IO_SQE_READ));
            CHECK(next_completion(&completion));
            CHECK(completion.status == VSR_IO_OK && completion.lease != NONE);
            release_lease(completion.lease);
        } else if (variant == CAPTURE) {
            vsr_io_store_capture_end(h.store, x, h.store->readable);
        }
        harness_run();
        CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREE);
        CHECK(vsr_io_store_entry_room(h.store) >= 1);
        CHECK(h.store->syncs_count == 0);
        /* Its own at least: in this log what the ring holds asks for the flush
         * that covers slot 0 before the room is 0. */
        CHECK(variant != FLUSH ||
              (disk.flushes >= 1 && h.store->flushed >= sequence));
        sequence = fill_slot(sequence + 1);
        CHECK(h.store->current == 0 && h.store->slots == 2);
        harness_close();
    }
}

/* The store asks for that flush only while there is no room: with some, the
 * floor waits for the next one that comes. */
static void test_room_spares_flush(void)
{
    struct config c = room_config();
    struct vsr_id x = {0x51, 1};
    uint64_t sequence;

    sequence = media_setup(&c);
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    store_run(txn_trim(++sequence, h.store->log_end - 1));
    disk.flushes = 0;
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    harness_run();
    CHECK(vsr_io_store_entry_room(h.store) >= 1);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_SEALED);
    CHECK(disk.flushes == 0 && h.store->reclaimed < sequence);
    harness_close();
}

/* A slot more is asked for while the log still takes entries, and the STOREs go
 * on behind its FALLOCATE. Without one, the disk being full, they go on in the
 * slots there are, and the status says what is waited for. */
static void test_growth_ahead(void)
{
    for (uint32_t refused = 0; refused < 2; ++refused) {
        struct config c = room_config();
        uint64_t sequence = 1;
        uint32_t stores = 0;
        uint64_t room;

        c.segments = 3;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        CHECK(h.store->growth == 0);
        store_run(txn_identity(sequence, VSR_MEMBER_FULL));
        while (pending_of(VSR_IO_SQE_FALLOCATE) == NONE) {
            uint64_t op = submit(txn_append(++sequence, 1, 250));

            run_but(VSR_IO_SQE_FALLOCATE);
            expect_completion(op, VSR_IO_OK);
        }
        room = vsr_io_store_entry_room(h.store);
        CHECK(room >= 1 && h.store->stores_count == 0);
        if (refused != 0) {
            harness_complete_with(pending_of(VSR_IO_SQE_FALLOCATE), -ENOSPC);
            CHECK(status_waiting() == ENOSPC);
        }
        while (vsr_io_store_entry_room(h.store) >= 1) {
            uint64_t op = submit(txn_append(++sequence, 1, 250));

            harness_poll();
            CHECK(h.store->stores_count == 0);
            run_but(VSR_IO_SQE_FALLOCATE);
            expect_completion(op, VSR_IO_OK);
            stores++;
        }
        CHECK(stores >= room && h.store->slots == 3);
        harness_run(); /* The FALLOCATE ends, or works at last. */
        CHECK(h.store->slots == 4 && status_waiting() == 0);
        CHECK(vsr_io_store_entry_room(h.store) >= 1);
        harness_close();
    }
}

/* A store whose transaction 1, ops 1 to 4, left the ring; the sequence the
 * next STORE takes. */
static uint64_t cold_setup(void)
{
    struct config c = base_config();
    uint64_t header_bytes;
    uint64_t max_record;

    derive(&header_bytes, &max_record);
    c.segment_bytes = round_up(header_bytes + 64 * max_record, BLOCK);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    expect_completion(submit(txn_append(1, 4, 200)), VSR_IO_OK);
    harness_run();
    return evict_first(2);
}

/* A cold read that fails for a reason that can pass goes out again, the same
 * range, after a delay that doubles up to a second and without its slab, and
 * the LOAD completes once, when one works. Meanwhile the status says so, the
 * cold loads behind it wait, and STOREs, writes and flushes go on. */
static void test_load_again(void)
{
    static const int32_t errors[] = {-EIO, -ENOMEM};

    for (uint32_t variant = 0; variant < ARRAY_COUNT(errors); ++variant) {
        uint64_t sequence = cold_setup();
        uint32_t free_slabs = h.io->pool.free_count;
        uint64_t delay = WAIT_MIN;
        const struct vsr_loaded *loaded;
        struct vsr_io_sqe first;
        uint32_t lease = NONE;
        uint64_t behind;
        uint64_t op;
        uint32_t at;

        op = load_log(sequence - 1, 1, 5, 4, limits.message_bytes);
        behind = load_log(sequence - 1, 2, 3, 1, limits.message_bytes);
        CHECK(harness_prepare() == 1);
        at = pending_of(VSR_IO_SQE_READ);
        first = h.pending[at].sqe;
        for (uint32_t i = 0; i < 10; ++i) {
            uint64_t failed = h.now;

            h.store->status_changed = 0;
            harness_complete_with(at, errors[variant]);
            CHECK(status_waiting() == -errors[variant]);
            CHECK(h.store->status_changed == (i == 0 ? 1u : 0u));
            CHECK(h.store->error == 0 && h.io->pool.free_count == free_slabs);
            harness_poll();
            CHECK(harness_prepare() == 0);
            if (i % 4 == 0) {
                uint64_t flushed = h.store->flushed;
                uint64_t sync_op;

                expect_completion(submit(txn_append(sequence, 1, 50)),
                                  VSR_IO_OK);
                sync_op = submit_sync(sequence);
                run_but(VSR_IO_SQE_READ);
                CHECK(h.pending_count == 0);
                expect_completion(sync_op, VSR_IO_OK);
                CHECK(h.store->flushed > flushed);
                sequence++;
            }
            h.now = failed + delay - 1;
            run_but(VSR_IO_SQE_READ); /* The idle superblock write. */
            CHECK(h.pending_count == 0);
            expect_no_completion();
            h.now = failed + delay;
            run_but(VSR_IO_SQE_READ);
            CHECK(h.pending_count == 1);
            at = pending_of(VSR_IO_SQE_READ);
            CHECK(at != NONE && h.pending[at].sqe.offset == first.offset &&
                  h.pending[at].sqe.length == first.length &&
                  h.pending[at].sqe.fd == first.fd);
            delay = next_delay(delay);
        }
        CHECK(delay == WAIT_MAX);
        h.replica->leases_free = 0; /* The LOAD waits for one: no failure. */
        harness_complete(at);
        CHECK(status_waiting() == 0);
        expect_no_completion();
        h.replica->leases_free = REGIONS;
        harness_poll();
        loaded = expect_loaded(op, VSR_IO_OK, &lease);
        CHECK(loaded->count == 4 && loaded->next == 5);
        for (uint32_t i = 0; i < 4; ++i) {
            check_entry(&((const struct vsr_entry *)loaded->items)[i], &txns[1],
                        i);
        }
        release_lease(lease);
        expect_no_completion();
        run_but(VSR_IO_SQE_READ);
        harness_complete(pending_of(VSR_IO_SQE_READ));
        loaded = expect_loaded(behind, VSR_IO_OK, &lease);
        check_entry(loaded->items, &txns[1], 1);
        release_lease(lease);
        expect_no_completion();
        /* The delays start over. */
        op = load_log(h.store->readable, 1, 2, 1, limits.message_bytes);
        CHECK(harness_prepare() == 1);
        harness_complete_with(pending_of(VSR_IO_SQE_READ), errors[variant]);
        harness_poll();
        CHECK(h.store->waits[VSR_IO_STORE_WAIT_READ].deadline ==
              h.now + WAIT_MIN);
        h.now += WAIT_MIN;
        harness_run();
        (void)expect_loaded(op, VSR_IO_OK, &lease);
        release_lease(lease);
        harness_close();
    }
}

/* What no wait mends: bytes that fail their checksum are CORRUPT, read once,
 * and an error of the descriptor fails the LOAD and fences the store. */
static void test_load_fails(void)
{
    uint64_t sequence = cold_setup();
    uint32_t free_slabs = h.io->pool.free_count;
    uint32_t lease = NONE;
    uint32_t reads = disk.reads;
    uint64_t op;

    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    CHECK(harness_prepare() == 1);
    disk.flip_armed = 1;
    disk.flip_offset = txns[1].file_offset + 60;
    harness_run();
    (void)expect_loaded(op, VSR_IO_CORRUPT, &lease);
    CHECK(disk.reads == reads + 1 && status_waiting() == 0);
    CHECK(h.store->state == VSR_IO_STORE_READY);
    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    CHECK(harness_prepare() == 1);
    harness_complete_with(pending_of(VSR_IO_SQE_READ), -EBADF);
    expect_completion(op, VSR_IO_FAILED);
    expect_no_completion();
    CHECK(h.store->state == VSR_IO_STORE_FAILED && status_waiting() == 0);
    CHECK(h.store->error == -EBADF && h.io->pool.free_count == free_slabs);
    harness_close();
}

/* A replica that stops sits out no delay of a read: it goes out once more at
 * once, and the store fails when that does. */
static void test_load_stop(void)
{
    for (uint32_t variant = 0; variant < 2; ++variant) {
        bool works = variant != 0;
        uint64_t sequence = cold_setup();
        uint32_t lease = NONE;
        uint64_t op;

        op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
        for (uint32_t i = 0; i < 4; ++i) {
            run_but(VSR_IO_SQE_READ);
            harness_complete_with(pending_of(VSR_IO_SQE_READ), -EIO);
            harness_poll();
            CHECK(harness_prepare() == 0);
            h.now = h.store->waits[VSR_IO_STORE_WAIT_READ].deadline;
        }
        h.now -= 1;
        h.replica->stopping = 1;
        harness_poll();
        CHECK(harness_prepare() == 1);
        expect_no_completion();
        if (works) {
            harness_run();
            (void)expect_loaded(op, VSR_IO_OK, &lease);
            release_lease(lease);
            CHECK(h.store->state == VSR_IO_STORE_READY);
        } else {
            harness_complete_with(pending_of(VSR_IO_SQE_READ), -EIO);
            expect_completion(op, VSR_IO_FAILED);
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            CHECK(h.store->error == -EIO);
        }
        CHECK(status_waiting() == 0);
        expect_no_completion();
        CHECK(vsr_io_store_close(h.store) == VSR_OK);
        harness_close();
    }
}

/* A CLIENT load that needs the base file while none is open completes RETRY,
 * which the next poll, due soon, gives to the core. Asked again once the file
 * is open, it has its answer. */
static void test_load_no_base(void)
{
    struct config c = base_config();
    struct vsr_id client = {0xC, 1};
    struct vsr_id x = {0x51, 1};
    const struct vsr_client_record *record;
    const struct vsr_loaded *loaded;
    struct vsr_io_piece piece;
    uint32_t lease = NONE;
    uint64_t number = 1;
    uint64_t sequence = 4;
    uint64_t op = 1;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 1, 16));
    store_run(txn_clients(3, 1, &client, &number, &op, 16));
    harness_capture(x);
    store_run(txn_publish(4, x, 1));
    while (vsr_io_store_hot(h.store, txns[3].file_offset,
                            (uint32_t)txns[3].bytes, &piece)) {
        store_run(txn_append(++sequence, 4, 200));
    }
    CHECK(h.store->base_slot >= 0);
    h.store->base_slot = -1;
    op = load_client(h.store->readable, client);
    harness_poll();
    CHECK(harness_prepare() == 0);
    CHECK(vsr_io_deadlines_earliest(&h.io->deadlines) <= h.io->now + WAIT_MIN);
    expect_completion(op, VSR_IO_RETRY);
    expect_no_completion();
    CHECK(h.store->state == VSR_IO_STORE_READY && status_waiting() == 0);
    h.store->base_slot = disk.base_slot;
    op = load_client(h.store->readable, client);
    harness_run();
    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    record = loaded->items;
    CHECK(record->request.number == 1 && record->result.data.size == 16);
    release_lease(lease);
    harness_close();
}

/* -------------------------------------------------------------------------
 * Hot loads pass a cold read (store.md "Loads")
 *
 * Over cold_setup: record 1 (ops 1 to 4) left the ring, the newest record is
 * in it. C1 loads ops 1 and 2, C2 ops 3 and 4, each by a read of its own; H
 * loads the four entries of the newest record. The core matches completions
 * by op and needs no order between LOADs, so H completes first, whatever cold
 * read is ahead of it; the cold ones complete in their order.
 * ---------------------------------------------------------------------- */

/* The READs pending: the store has at most one cold read out. */
static uint32_t reads_pending(void)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < PENDING_MAX; ++i) {
        if (h.pending[i].state == 1 &&
            h.pending[i].sqe.opcode == VSR_IO_SQE_READ) {
            n++;
        }
    }
    return n;
}

/* A LOG load at `sequence` of the four entries of record `s`, which are in the
 * ring. */
static uint64_t load_record(uint64_t sequence, uint64_t s)
{
    uint64_t first = txns[s].entries[0].op;

    return load_log(sequence, first, first + 4, 4, limits.message_bytes);
}

/* The completion of a load_record of record `s`: the four entries. */
static void expect_record(uint64_t op, uint64_t s)
{
    const struct vsr_loaded *loaded;
    uint32_t lease = NONE;

    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4 && loaded->next == txns[s].entries[0].op + 4);
    for (uint32_t i = 0; i < 4; ++i) {
        check_entry(&((const struct vsr_entry *)loaded->items)[i], &txns[s], i);
    }
    release_lease(lease);
}

/* H, at once: it completes in the call that queues it, copied from the ring. */
static void load_hot_now(uint64_t sequence)
{
    const struct vsr_loaded *loaded;
    uint32_t lease = NONE;
    uint64_t op = load_record(sequence, sequence);

    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 4);
    for (uint32_t i = 0; i < 4; ++i) {
        const struct vsr_entry *entry =
            &((const struct vsr_entry *)loaded->items)[i];

        check_entry(entry, &txns[sequence], i);
        check_copied(entry, lease);
    }
    release_lease(lease);
}

/* The completion of a cold load of ops `first` and `first + 1` of record 1. */
static void expect_cold(uint64_t op, uint64_t first)
{
    const struct vsr_loaded *loaded;
    const struct vsr_entry *entries;
    uint32_t lease = NONE;

    loaded = expect_loaded(op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 2 && loaded->next == first + 2);
    entries = loaded->items;
    check_entry(&entries[0], &txns[1], (uint32_t)first - 1);
    check_entry(&entries[1], &txns[1], (uint32_t)first);
    release_lease(lease);
}

/* Queue [C1, H, C2] with C1's read failing with EIO again and again: the store
 * waits it out, and its status says EIO. H completes at once, before C1, and so
 * does every hot LOAD while C1 waits or its next try is out. C2's read waits
 * for C1's: one read is out at a time. Once reads work again C1 completes, then
 * C2. */
static void test_load_hot_passes_failing(void)
{
    uint64_t sequence = cold_setup();
    uint64_t readable = sequence - 1;
    uint32_t free_slabs = h.io->pool.free_count;
    uint64_t c1;
    uint64_t c2;

    c1 = load_log(readable, 1, 3, 2, limits.message_bytes);
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    harness_complete_with(pending_of(VSR_IO_SQE_READ), -EIO);
    CHECK(status_waiting() == EIO);
    load_hot_now(readable);
    c2 = load_log(readable, 3, 5, 2, limits.message_bytes);
    expect_no_completion();
    for (uint32_t i = 0; i < 5; ++i) {
        harness_poll();
        CHECK(harness_prepare() == 0); /* The delay runs, for C2 too. */
        load_hot_now(readable);
        h.now = h.store->waits[VSR_IO_STORE_WAIT_READ].deadline;
        harness_poll();
        CHECK(harness_prepare() == 1 && reads_pending() == 1);
        load_hot_now(readable);
        harness_complete_with(pending_of(VSR_IO_SQE_READ), -EIO);
        CHECK(status_waiting() == EIO);
        expect_no_completion();
    }
    harness_poll();
    h.now = h.store->waits[VSR_IO_STORE_WAIT_READ].deadline;
    harness_poll();
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    CHECK(status_waiting() == 0);
    expect_cold(c1, 1);
    expect_no_completion();
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_cold(c2, 3);
    expect_no_completion();
    CHECK(h.store->loads_count == 0 && h.io->pool.free_count == free_slabs);
    harness_close();
}

/* Queue [C1, H, C2] with C1's read out and not completing: H completes at once,
 * and a hot LOAD that waits for a lease completes at the poll after one is
 * freed, the read still out. C2's read goes out neither while C1's is out nor
 * while C1, read, waits for a lease: C1 completes first, then C2. */
static void test_load_hot_passes_reading(void)
{
    uint64_t sequence = cold_setup();
    uint64_t readable = sequence - 1;
    uint32_t free_slabs = h.io->pool.free_count;
    uint32_t leases_held[REGIONS];
    uint32_t taken = 0;
    uint32_t lease;
    uint64_t c1;
    uint64_t c2;
    uint64_t op;

    c1 = load_log(readable, 1, 3, 2, limits.message_bytes);
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    load_hot_now(readable);
    c2 = load_log(readable, 3, 5, 2, limits.message_bytes);
    for (uint32_t i = 0; i < 3; ++i) {
        harness_poll();
        CHECK(harness_prepare() == 0 && reads_pending() == 1);
        load_hot_now(readable);
    }
    while ((lease = vsr_io_lease_alloc(h.replica, NONE)) != NONE) {
        leases_held[taken++] = lease;
    }
    op = load_record(readable, readable);
    harness_poll();
    expect_no_completion();
    vsr_io_lease_release(h.replica, leases_held[--taken]);
    harness_poll();
    expect_record(op, readable);
    CHECK(reads_pending() == 1);
    /* C1's read completes with no lease free: C2 still waits. */
    leases_held[taken++] = vsr_io_lease_alloc(h.replica, NONE);
    CHECK(h.replica->leases_free == 0);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    harness_poll();
    CHECK(harness_prepare() == 0);
    expect_no_completion();
    while (taken > 0) {
        vsr_io_lease_release(h.replica, leases_held[--taken]);
    }
    harness_poll();
    expect_cold(c1, 1);
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_cold(c2, 3);
    expect_no_completion();
    CHECK(h.store->loads_count == 0 && h.io->pool.free_count == free_slabs);
    harness_close();
}

/* Queue [C1, H, C2] with C1's read out and no FREE slab for H, whose records
 * then leave the ring: H is read cold, in the cold order, after C1 and before
 * C2, from its record's place in the file, and completes with its entries. */
static void test_load_hot_turns_cold(void)
{
    uint64_t sequence = cold_setup();
    uint64_t readable = sequence - 1;
    uint64_t s = readable;
    uint32_t held[SLABS];
    struct vsr_io_piece piece;
    struct vsr_io_sqe read;
    uint32_t slabs;
    uint64_t c1;
    uint64_t c2;
    uint64_t op;

    c1 = load_log(readable, 1, 3, 2, limits.message_bytes);
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    slabs = slabs_take(held);
    op = load_record(readable, s);
    c2 = load_log(readable, 3, 5, 2, limits.message_bytes);
    expect_no_completion();
    while (vsr_io_store_hot(h.store, txns[s].file_offset,
                            (uint32_t)txns[s].bytes, &piece)) {
        expect_completion(submit(txn_append(sequence, 4, 200)), VSR_IO_OK);
        run_but(VSR_IO_SQE_READ);
        sequence++;
        CHECK(sequence < 256);
    }
    expect_no_completion();
    CHECK(reads_pending() == 1);
    while (slabs > 0) {
        vsr_io_pool_release(&h.io->pool, held[--slabs]);
    }
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_cold(c1, 1);
    expect_no_completion();
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    read = h.pending[pending_of(VSR_IO_SQE_READ)].sqe;
    CHECK(read.offset <= txns[s].file_offset &&
          read.offset + read.length >= txns[s].file_offset + txns[s].bytes);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_record(op, s);
    expect_no_completion();
    CHECK(harness_prepare() == 1 && reads_pending() == 1);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    expect_cold(c2, 3);
    expect_no_completion();
    harness_run();
    harness_close();
}

/* After the growth's the status names the cold read's errno, then those of the
 * clients files: the load of one, the writing of one, a sync. Each is there
 * until its own kind succeeds. */
static void test_waiting_order_reads(void)
{
    struct vsr_io_store *store;
    uint32_t lease = NONE;
    uint64_t sequence = cold_setup();
    uint64_t op;

    store = h.store;
    vsr_io_store_file_failed(store, VSR_IO_STORE_WAIT_FILE_SYNC, -EBADF);
    CHECK(status_waiting() == 0); /* Nothing to wait for. */
    store->status_changed = 0;
    vsr_io_store_file_failed(store, VSR_IO_STORE_WAIT_FILE_SYNC, -EDQUOT);
    CHECK(status_waiting() == EDQUOT && store->status_changed == 1);
    vsr_io_store_file_failed(store, VSR_IO_STORE_WAIT_FILE_WRITE, -ENOSPC);
    CHECK(status_waiting() == ENOSPC);
    op = load_log(sequence - 1, 1, 2, 1, limits.message_bytes);
    expect_completion(submit(txn_append(sequence, 1, 50)), VSR_IO_OK);
    CHECK(harness_prepare() == 2);
    harness_complete_with(pending_of(VSR_IO_SQE_READ), -ENOMEM);
    CHECK(status_waiting() == ENOMEM);
    /* The errno of a growth, set by hand: no cold LOAD comes with one here. */
    vsr_io_store_file_failed(store, VSR_IO_STORE_WAIT_GROWTH, -ENODATA);
    CHECK(status_waiting() == ENODATA);
    vsr_io_store_file_worked(store, VSR_IO_STORE_WAIT_GROWTH);
    CHECK(status_waiting() == ENOMEM);
    harness_complete_with(pending_of(VSR_IO_SQE_WRITE), -EIO);
    CHECK(status_waiting() == EIO);
    harness_poll();
    h.now += WAIT_MIN;
    harness_poll();
    CHECK(harness_prepare() == 2); /* Neither holds the other. */
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(status_waiting() == ENOMEM);
    harness_complete(pending_of(VSR_IO_SQE_READ));
    (void)expect_loaded(op, VSR_IO_OK, &lease);
    release_lease(lease);
    CHECK(status_waiting() == ENOSPC);
    vsr_io_store_file_worked(store, VSR_IO_STORE_WAIT_FILE_WRITE);
    CHECK(status_waiting() == EDQUOT);
    vsr_io_store_file_worked(store, VSR_IO_STORE_WAIT_FILE_SYNC);
    CHECK(status_waiting() == 0);
    harness_close();
}

/* A PAD that covers a whole block is skipped, but a record behind it of
 * a sequence beyond the next ends the chain: the log recovers to the
 * record before the gap, and the next record written there is found by
 * the next recovery while the old one behind is rejected by its run. */
static void test_review_scan_gap(void)
{
    struct config c = plain_config();
    unsigned char *block;
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(4, 4);
    disk_crash(false);
    block = disk_image + txns[3].file_offset;
    CHECK(txns[3].file_offset % BLOCK == 0);
    memset(block, 0, BLOCK);
    vsr_io_put_u32(block, VSR_IO_PAD_MAGIC);
    vsr_io_put_u32(block + 4, BLOCK);
    expect_recovered(&c, 2);
    CHECK(h.store->file_head == txns[3].file_offset);
    store_run(txn_append(3, 1, 50));
    op = submit_sync(3);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    expect_recovered(&c, 3);
    harness_close();
}

/* The successor rule (decisions/recovery-successor-rule): among the headers
 * naming the sequence the chain ended at, one of a run below the chain's does
 * not qualify, and of those that do the greatest number wins, whatever records
 * lie behind the others. Slot 2 is forged from slot 1 (segment 2, run 1):
 * segment 3 with a differing first record; then segment 3 of run 0. */
static void test_review_successor_rules(void)
{
    struct config c = plain_config();
    const struct vsr_loaded *loaded = NULL;
    uint32_t lease = NONE;
    uint64_t sequence;
    uint64_t op;

    c.segments = c.max_segments = 3;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    sequence = fill_slot(2); /* Opened slot 1 with its record. */
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->segments[2].number == 0);
    for (uint32_t k = 0; k < 2; ++k) {
        uint32_t run = 1 - k; /* Then a run below the chain's. */
        uint64_t at;

        disk_crash(false);
        memcpy(disk_image + slot_offset(2), disk_image + slot_offset(1),
               (size_t)c.segment_bytes);
        vsr_io_put_u64(disk_image + slot_offset(2) + 16, 3);
        vsr_io_put_u32(disk_image + slot_offset(2) + 32, run);
        image_fix_header(2);
        at = slot_offset(2) + (txns[sequence].file_offset - slot_offset(1));
        disk_image[at + vsr_io_get_u32(disk_image + at + 4) - 9] ^= 0x55;
        image_fix_record(at);
        harness_open_keep(&c, true);
        CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) == VSR_IO_OK);
        CHECK(loaded->sequence == sequence);
        release_lease(lease);
        if (run == 1) {
            CHECK(h.store->current == 2 && h.store->segments[2].number == 3);
            CHECK(h.store->segments[1].number == 0);
            CHECK(op_ref(txns[sequence].entries[0].op)->offset == at);
        } else {
            CHECK(h.store->current == 1 && h.store->segments[1].number == 2);
            CHECK(h.store->segments[2].number == 0);
            CHECK(op_ref(txns[sequence].entries[0].op)->offset ==
                  txns[sequence].file_offset);
        }
    }
    harness_close();
}

/* Every valid header's durable_floor raises F: a segment opened after
 * a SYNC carries the acknowledged sequence, and when its only record is
 * lost and the acknowledged record damaged, the header alone makes the
 * scan that ends below it CORRUPT. */
static void test_review_header_floor(void)
{
    struct config c = plain_config();
    struct vsr_io_wire_segment fixed;
    uint64_t sequence = 1;
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    for (;;) {
        const struct txn *t = txn_append(sequence + 1, 2, 100);

        if (h.store->segments[0].used + t->bytes > c.segment_bytes) {
            break;
        }
        store_run(t);
        sequence++;
    }
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    store_run(txn_append(sequence + 1, 2, 100)); /* Opens slot 1. */
    CHECK(h.store->current == 1);
    read_header(1, &fixed);
    CHECK(fixed.durable_floor == sequence && fixed.last_sequence == sequence);
    CHECK(h.store->durable == sequence && h.store->flushed == sequence);
    disk_lose_block(txns[sequence + 1].file_offset / BLOCK);
    disk_image[txns[sequence].file_offset + 48] ^= 0x10;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

/* A file shorter than the slots its superblock names is damage. */
static void test_review_short_file(void)
{
    struct config c = plain_config();

    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(3, 3);
    CHECK(disk.size == 2 * BLOCK + 2 * c.segment_bytes);
    disk.size -= c.segment_bytes;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
    harness_close();
}

/* The hold of decisions/tail-ring simulates the whole packing, a seal whose
 * header does not fit before the ring's end included: it goes to the next
 * lap, and the record after it lands on the lap's first bytes. Only unwritten
 * bytes hold, and those are all behind the head: with the last record's write
 * still to issue the STORE packs at once, and the disk model sees no write
 * reach a byte before its predecessors'. */
static void test_review_seal_wrap(void)
{
    struct config c = base_config();
    uint64_t ring = c.cache_bytes;
    uint64_t sequence = 1;
    uint64_t op;

    c.segment_bytes = ring - BLOCK;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    CHECK(h.store->ring_size == ring && h.store->head == h.header_bytes);
    expect_completion(submit(txn_append(sequence++, 1, 8)), VSR_IO_OK);
    harness_run();
    while (h.store->head < ring - 2 * BLOCK) {
        expect_completion(submit(txn_append(sequence++, 1, 8)), VSR_IO_OK);
        harness_run();
        CHECK(h.store->head % BLOCK == 0);
    }
    CHECK(h.store->head == ring - 2 * BLOCK && h.store->current == 0);
    /* One record unwritten, then a record that does not fit the segment. */
    expect_completion(submit(txn_append(sequence++, 1, 8)), VSR_IO_OK);
    CHECK(h.store->issued == ring - 2 * BLOCK &&
          h.store->head > h.store->issued);
    op = submit(append_of(sequence++, 600));
    CHECK(h.store->stores_count == 0 && h.store->current == 1);
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->head == ring + h.header_bytes + 600);
    harness_run();
    CHECK(h.store->written == sequence - 1);
    harness_close();
}

/* decisions/freeing-floor: a slot freed after the superblock write was issued
 * is not named absent by that write, so its completion under a dirty
 * superblock releases nothing; the STORE that needs the slot waits for
 * the next write. Slot 1 is kept from the first freeing by a cold LOAD
 * reading from it, then freed by the second RECLAIM while the write of
 * the first is out. */
static void test_review_freeing_dirty(void)
{
    struct config c = script_config(VSR_IO_SYNC_DSYNC);
    struct vsr_id x = {0x51, 1};
    const struct vsr_loaded *loaded;
    const struct txn *t;
    uint64_t sequence;
    uint64_t opened;
    uint64_t trim;
    uint64_t load_op;
    uint64_t store_op;
    uint32_t lease = NONE;
    uint32_t at;

    c.segments = 3;
    c.max_segments = 3;
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    opened = fill_slot(2);            /* Opened slot 1. */
    sequence = fill_slot(opened + 1); /* Opened slot 2. */
    trim = ++sequence;
    store_run(txn_trim(trim, h.store->log_end - 1));
    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    for (;;) {
        t = txn_append(++sequence, 4, 250);
        if (h.store->segments[2].used + t->bytes > c.segment_bytes) {
            break;
        }
        store_run(t);
    }
    CHECK(h.store->written == sequence - 1);
    /* A cold read from slot 1 keeps it. */
    load_op = load_log(trim - 1, txns[opened].entries[0].op,
                       txns[opened].entries[0].op + 1, 1, limits.message_bytes);
    CHECK(h.store->loads_count == 1);
    CHECK(harness_prepare() == 1);
    at = pending_of(VSR_IO_SQE_READ);
    CHECK(at != NONE && h.pending[at].sqe.offset >= slot_offset(1) &&
          h.pending[at].sqe.offset < slot_offset(2));
    expect_completion(submit_reclaim(h.store->readable), VSR_IO_OK);
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_SEALED);
    CHECK(h.store->start_slot == 1 && h.store->superblock_dirty == 1);
    CHECK(harness_prepare() == 1);
    CHECK(pending_of(VSR_IO_SQE_WRITE) != NONE);
    harness_complete(at); /* The read: slot 1 may free now. */
    loaded = expect_loaded(load_op, VSR_IO_OK, &lease);
    CHECK(loaded->count == 1);
    release_lease(lease);
    expect_completion(submit_reclaim(h.store->readable + 1), VSR_IO_OK);
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_FREEING);
    CHECK(h.store->start_slot == 2 && h.store->superblock_dirty == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE)); /* Names slot 1. */
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_FREEING);
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_FREEING);
    store_op = submit(t);
    CHECK(h.store->stores_count == 1); /* Held for the next write. */
    CHECK(harness_prepare() == 1);
    harness_complete(pending_of(VSR_IO_SQE_WRITE));
    CHECK(h.store->segments[0].phase == VSR_IO_SEGMENT_HEADER);
    CHECK(h.store->segments[1].phase == VSR_IO_SEGMENT_FREE);
    expect_completion(store_op, VSR_IO_OK);
    harness_run();
    expect_no_completion();
    harness_close();
}

/* decisions/index-apply: a change descriptor whose payload lies inside the
 * descriptor area is damage even when nothing decodes the payload (a
 * TRIM), at recovery as at a STORE. */
static void test_review_descriptor_overlap(void)
{
    struct config c = plain_config();
    struct vsr_id x = {0x51, 1};
    unsigned char *record;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_WITNESS)); /* No clients file. */
    store_run(txn_append(2, 2, 100));
    store_run(txn_publish(3, x, 1));
    store_run(txn_trim(4, 2));
    record = disk_image + txns[4].file_offset;
    CHECK(vsr_io_get_u32(record + 48) == VSR_STORE_TRIM);
    CHECK(vsr_io_get_u32(record + 48 + 20) == 0); /* No payload. */
    vsr_io_put_u32(record + 48 + 16, 56); /* Inside its own descriptor. */
    image_fix_record(txns[4].file_offset);
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

/* -------------------------------------------------------------------------
 * Refusals: a log written under other options (store-open.md, "Refusals")
 * ---------------------------------------------------------------------- */

/* Sizes that hold for blocks of BLOCK and of twice that, with room in the
 * ring for larger limits. */
static struct config refuse_config(uint64_t block)
{
    struct config c = plain_config();

    c.block_bytes = (uint32_t)block;
    c.segment_bytes = round_up(c.segment_bytes, 2 * BLOCK);
    c.write_behind_bytes = c.segment_bytes;
    c.cache_bytes = round_up(c.cache_bytes, 2 * BLOCK) + 8 * BLOCK;
    c.segments = 3;
    c.max_segments = 3;
    return c;
}

/* A log of transactions 1 to 4, six ops, recovered once: the identity is in
 * both superblocks. */
static void refuse_log(const struct config *c)
{
    harness_open(c);
    harness_start(VSR_START_NEW);
    plain_run(4, 4);
    expect_recovered(c, 4);
}

/* The option `refused` names, other than `c` and the limits have it. */
static void change_option(struct config *c, uint32_t refused)
{
    switch (refused) {
    case VSR_IO_STORE_REFUSED_CLUSTER:
        c->identity.cluster.lo++;
        break;
    case VSR_IO_STORE_REFUSED_REPLICA:
        c->identity.replica++;
        break;
    case VSR_IO_STORE_REFUSED_DURABILITY:
        c->identity.durability = VSR_REPLICATED;
        c->durability = VSR_REPLICATED;
        break;
    case VSR_IO_STORE_REFUSED_BLOCK_BYTES:
        c->block_bytes =
            (uint32_t)(c->block_bytes == BLOCK ? 2 * BLOCK : BLOCK);
        break;
    case VSR_IO_STORE_REFUSED_SEGMENT_BYTES:
        c->segment_bytes *= 2;
        break;
    case VSR_IO_STORE_REFUSED_HEADER_BLOCKS:
        limits.manifest_bytes = 256; /* A header of one more block. */
        break;
    case VSR_IO_STORE_REFUSED_MAX_SEGMENTS:
        c->segments = 2;
        c->max_segments = 2;
        break;
    default:
        CHECK(false);
    }
}

/* The options a superblock names, in the order they are compared. */
static const uint32_t superblock_options[] = {
    VSR_IO_STORE_REFUSED_CLUSTER,       VSR_IO_STORE_REFUSED_REPLICA,
    VSR_IO_STORE_REFUSED_DURABILITY,    VSR_IO_STORE_REFUSED_BLOCK_BYTES,
    VSR_IO_STORE_REFUSED_SEGMENT_BYTES, VSR_IO_STORE_REFUSED_HEADER_BLOCKS,
    VSR_IO_STORE_REFUSED_MAX_SEGMENTS,
};

/* Writes `format` into the superblocks that are there, their CRC good. */
static void image_format(const struct config *c, uint32_t format)
{
    for (uint32_t copy = 0; copy < 2; ++copy) {
        unsigned char *block = disk_image + (size_t)copy * c->block_bytes;

        if (vsr_io_get_u32(block) == 0) {
            continue;
        }
        vsr_io_put_u32(block + 4, format);
        vsr_io_put_u32(block + 96, vsr_io_crc32c(0, block, 96));
    }
}

/* One option changed is a refusal that names it, whether copy A is valid or
 * only copy B; a start under the old options then recovers the log. Of more
 * options changed, the first in the order of the superblock is named. */
static void test_refuse_options(void)
{
    for (uint32_t torn = 0; torn < 2; ++torn) {
        for (uint32_t i = 0; i < ARRAY_COUNT(superblock_options); ++i) {
            struct config c = refuse_config(BLOCK);
            struct config one = c;
            struct config rest = c;

            refuse_log(&c);
            if (torn != 0) {
                memset(disk_image, 0, BLOCK);
            }
            change_option(&one, superblock_options[i]);
            expect_refused(&one, VSR_START_RECOVER, superblock_options[i]);
            for (uint32_t j = i; j < ARRAY_COUNT(superblock_options); ++j) {
                change_option(&rest, superblock_options[j]);
            }
            expect_refused(&rest, VSR_START_RECOVER, superblock_options[i]);
            limits = default_limits;
            expect_recovered(&c, 4);
            harness_close();
        }
        /* A log of larger blocks, under the smaller ones. */
        {
            struct config c = refuse_config(2 * BLOCK);
            struct config other = c;

            refuse_log(&c);
            if (torn != 0) {
                memset(disk_image, 0, 2 * BLOCK);
            }
            change_option(&other, VSR_IO_STORE_REFUSED_BLOCK_BYTES);
            expect_refused(&other, VSR_START_RECOVER,
                           VSR_IO_STORE_REFUSED_BLOCK_BYTES);
            expect_recovered(&c, 4);
            harness_close();
        }
        /* Format 2 and the next, whatever else differs. */
        for (uint32_t format = 2; format <= 4; format += 2) {
            struct config c = refuse_config(BLOCK);
            struct config other = c;

            refuse_log(&c);
            CHECK(vsr_io_get_u32(disk_image + 4) == 3);
            if (torn != 0) {
                memset(disk_image, 0, BLOCK);
            }
            image_format(&c, format);
            expect_refused(&c, VSR_START_RECOVER, VSR_IO_STORE_REFUSED_FORMAT);
            change_option(&other, VSR_IO_STORE_REFUSED_CLUSTER);
            expect_refused(&other, VSR_START_RECOVER,
                           VSR_IO_STORE_REFUSED_FORMAT);
            image_format(&c, 3);
            expect_recovered(&c, 4);
            harness_close();
        }
    }
}

/* Both superblocks as a crash leaves them that lost the write of the
 * identity. */
static void image_forget_identity(void)
{
    for (uint32_t copy = 0; copy < 2; ++copy) {
        struct vsr_io_wire_superblock superblock;

        read_superblock(copy, &superblock);
        superblock.cluster_hi = 0;
        superblock.cluster_lo = 0;
        superblock.replica = 0;
        superblock.durability = 0;
        vsr_io_codec_put_superblock(
            &superblock, disk_image + (size_t)copy * h.options.block_bytes,
            h.options.block_bytes);
    }
}

/* A log whose slot 0 was freed: it starts in slot 1, whose header alone
 * names the identity. Returns its last sequence. */
static uint64_t advanced_log(const struct config *c)
{
    struct vsr_id x = {0x51, 1};
    uint64_t sequence = media_trim(media_setup(c));
    uint64_t op;

    harness_capture(x);
    store_run(txn_publish(++sequence, x, h.store->log_end - 1));
    expect_completion(submit_reclaim(sequence), VSR_IO_OK);
    op = submit_sync(sequence);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    CHECK(h.store->segments[0].number == 0 && h.store->start_slot == 1);
    return sequence;
}

/* A superblock without an identity leaves the judgement to the log: the
 * IDENTITY record, or the start segment's header once that record is
 * gone. */
static void test_refuse_identity(void)
{
    static const uint32_t changed[] = {VSR_IO_STORE_REFUSED_CLUSTER,
                                       VSR_IO_STORE_REFUSED_REPLICA,
                                       VSR_IO_STORE_REFUSED_DURABILITY};

    for (uint32_t header = 0; header < 2; ++header) {
        struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
        uint64_t sequence = 4;

        c.segments = c.max_segments = 2;
        if (header != 0) {
            sequence = advanced_log(&c);
        } else {
            harness_open(&c);
            harness_start(VSR_START_NEW);
            plain_run(4, 4);
        }
        for (uint32_t i = 0; i < ARRAY_COUNT(changed); ++i) {
            struct config other = c;

            image_forget_identity();
            change_option(&other, changed[i]);
            expect_refused(&other, VSR_START_RECOVER, changed[i]);
            expect_recovered(&c, sequence);
        }
        harness_close();
    }
}

/* NEW and JOIN are refused over a log whose start segment's header says that
 * records came before it, even when the chain takes none. Over a log whose
 * first record the chain takes they are too, and over one without a record
 * they go on (test_recover_modes). */
static void test_refuse_used(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    unsigned char first[BLOCK];
    unsigned char *record;
    uint64_t sequence;

    c.segments = c.max_segments = 2;
    sequence = advanced_log(&c);
    record = disk_image + slot_offset(1) + h.header_bytes;
    memcpy(first, record, BLOCK);
    for (uint32_t lost = 0; lost < 2; ++lost) {
        if (lost != 0) {
            memset(record, 0, BLOCK); /* The chain takes none. */
        }
        expect_refused(&c, VSR_START_NEW, VSR_IO_STORE_REFUSED_USED);
        expect_refused(&c, VSR_START_JOIN, VSR_IO_STORE_REFUSED_USED);
    }
    memcpy(record, first, BLOCK);
    expect_recovered(&c, sequence);
    harness_close();
}

/* More ops than max_entries, whether the ring of op references has room for
 * them (five rounds up to eight) or not, and more clients than max_clients,
 * a CLIENTS record's or an entry's: refused. As many as there are fit. */
static void test_refuse_counts(void)
{
    struct vsr_id ids[3] = {{0x31, 1}, {0x32, 1}, {0x33, 1}};
    uint64_t numbers[3] = {1, 1, 1};
    uint64_t ops[3] = {1, 1, 1};
    struct config c = plain_config();
    struct config tight = c;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(4, 4);
    CHECK(h.store->log_end - h.store->log_begin == 6);
    for (tight.max_entries = 4; tight.max_entries < 6; ++tight.max_entries) {
        expect_refused(&tight, VSR_START_RECOVER,
                       VSR_IO_STORE_REFUSED_MAX_ENTRIES);
    }
    expect_recovered(&tight, 4);
    harness_close();
    for (uint32_t order = 0; order < 2; ++order) {
        tight = c;
        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        store_run(order == 0 ? txn_append(2, 1, 8)
                             : txn_clients(2, 3, ids, numbers, ops, 8));
        store_run(order == 0 ? txn_clients(3, 3, ids, numbers, ops, 8)
                             : txn_append(3, 1, 8));
        CHECK(h.store->clients_count == 4);
        /* Three have a record; the fourth is known from a retained request
         * alone, which the core let in (decisions/core-admits-clients). */
        tight.max_clients = 2;
        expect_refused(&tight, VSR_START_RECOVER,
                       VSR_IO_STORE_REFUSED_MAX_CLIENTS);
        tight.max_clients = 3;
        expect_recovered(&tight, 3);
        CHECK(h.store->clients_count == 4);
        harness_close();
    }
}

/* The log on the image, written under the limits as they are now: refused
 * under `tight`, recovered under `fits`. */
static void expect_limit(const struct config *c, const struct vsr_limits *tight,
                         const struct vsr_limits *fits, uint64_t sequence)
{
    limits = *tight;
    expect_refused(c, VSR_START_RECOVER, VSR_IO_STORE_REFUSED_LIMITS);
    limits = *fits;
    expect_recovered(c, sequence);
}

/* Limits under which a record of `bytes` is the longest. */
static struct vsr_limits record_limits(uint64_t bytes)
{
    struct vsr_limits fits = limits;
    uint64_t limit;

    fits.batch_entries = 1;
    fits.message_bytes = 0;
    CHECK(vsr_io_codec_record_limit(&fits, &limit) == VSR_OK);
    CHECK(limit < bytes);
    fits.message_bytes = (uint32_t)(bytes - limit);
    CHECK(vsr_io_codec_record_limit(&fits, &limit) == VSR_OK);
    CHECK(limit == bytes);
    return fits;
}

/* A command, a result, a checkpoint's manifest and a whole record, each one
 * step above its limit and then at it. */
static void test_refuse_content(void)
{
    struct vsr_id client = {0x31, 1};
    struct vsr_id x = {0x51, 1};
    uint64_t number = 1;
    uint64_t op = 1;
    struct config c;

    for (uint32_t content = 0; content < 4; ++content) {
        struct vsr_limits tight;
        struct vsr_limits fits;

        limits = default_limits;
        if (content == 3) {
            set_record_limits();
        }
        c = plain_config();
        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_WITNESS));
        store_run(txn_append(2, 2, 8));
        fits = limits;
        switch (content) {
        case 0:
            store_run(txn_append(3, 2, 104));
            fits.command_bytes = 104;
            tight = fits;
            tight.command_bytes = 103;
            break;
        case 1:
            store_run(txn_clients(3, 1, &client, &number, &op, 24));
            fits.result_bytes = 24;
            tight = fits;
            tight.result_bytes = 23;
            break;
        case 2:
            store_run(txn_publish(3, x, 1));
            fits.manifest_bytes = 16;
            tight = fits;
            tight.manifest_bytes = 15;
            break;
        default:
            store_run(txn_append(3, 4, 768));
            fits = record_limits(txns[3].bytes);
            tight = fits;
            tight.message_bytes -= 8;
            break;
        }
        expect_limit(&c, &tight, &fits, 3);
        harness_close();
    }
}

/* A PUBLISH whose manifest is `manifest` bytes. */
static const struct txn *txn_publish_small(uint64_t sequence, struct vsr_id id,
                                           uint64_t op, size_t manifest)
{
    (void)txn_publish(sequence, id, op);
    txns[sequence].manifest.size = manifest;
    txns[sequence].checkpoint.manifest.size = manifest;
    return txn_finish(&txns[sequence]);
}

/* The header of a live segment above a limit is refused, though every record
 * the recovery reads fits; that of a freed one doesn't count. The checkpoint
 * with the long manifest is in slot 0; what slot 1's header, and slot 2's,
 * the start of the log in the end, carry of it depends on `replaced`. */
static void test_refuse_headers(void)
{
    for (uint32_t replaced = 0; replaced < 2; ++replaced) {
        struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
        struct vsr_id ids[3] = {{0x51, 1}, {0x52, 1}, {0x53, 1}};
        struct vsr_io_wire_segment fixed;
        struct vsr_limits fits = limits;
        struct vsr_limits tight;
        uint64_t sequence = 3;
        uint64_t op;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_WITNESS));
        store_run(txn_append(2, 1, 8));
        store_run(txn_publish(3, ids[0], 1));
        sequence = fill_slot(sequence + 1);
        if (replaced != 0) {
            store_run(txn_publish_small(++sequence, ids[1], 1, 8));
        }
        sequence = fill_slot(sequence + 1);
        CHECK(h.store->current == 2);
        op = h.store->log_end - 1;
        store_run(txn_publish_small(++sequence, ids[2], op, 8));
        store_run(txn_trim(++sequence, op));
        expect_completion(submit_reclaim(sequence), VSR_IO_OK);
        op = submit_sync(sequence);
        harness_run();
        expect_completion(op, VSR_IO_OK);
        CHECK(h.store->start_slot == 2 && h.store->segments[1].number == 0);
        read_header(1, &fixed); /* Freed, and still a header. */
        CHECK(fixed.segment == 2);
        fits.manifest_bytes = replaced != 0 ? 8 : 16;
        tight = fits;
        tight.manifest_bytes--;
        expect_limit(&c, &tight, &fits, sequence);
        harness_close();
    }
}

/* The snapshot module ends the base load of a recovery REFUSED: the RECOVERY
 * load does, with the module's reason, or LIMITS, and before any write. The
 * one of a held STORE fails it, and the store: nothing a running store
 * takes is another start's. */
static void test_refuse_base(void)
{
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_io_store_status status;
    struct vsr_id x = {0x51, 1};
    struct vsr_id z = {0x53, 1};
    uint64_t op;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_FULL));
    store_run(txn_append(2, 2, 8));
    harness_capture(x);
    store_run(txn_publish(3, x, 1));
    for (uint32_t named = 0; named < 2; ++named) {
        disk_crash(false);
        harness_open_keep(&c, true);
        op = open_load(VSR_START_RECOVER);
        harness_run();
        CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
        vsr_io_store_base_begin(h.store);
        if (named != 0) {
            CHECK(vsr_io_store_refuse(h.store,
                                      VSR_IO_STORE_REFUSED_MAX_CLIENTS) ==
                  VSR_IO_REFUSED);
        }
        vsr_io_store_base_resume(h.store, VSR_IO_REFUSED);
        harness_run();
        expect_completion(op, VSR_IO_REFUSED);
        vsr_io_store_status(h.store, &status);
        CHECK(status.refused == (named != 0 ? VSR_IO_STORE_REFUSED_MAX_CLIENTS
                                            : VSR_IO_STORE_REFUSED_LIMITS));
        CHECK(disk.writes == 0);
    }
    expect_recovered(&c, 3);
    op = submit(txn_restore(4, z, 2, VSR_MEMBER_FULL));
    CHECK(vsr_io_store_base_wanted(h.store, NULL, NULL));
    CHECK(vsr_io_store_refuse(h.store, VSR_IO_STORE_REFUSED_MAX_CLIENTS) ==
          VSR_IO_FAILED);
    vsr_io_store_base_resume(h.store, VSR_IO_REFUSED);
    expect_completion(op, VSR_IO_FAILED);
    vsr_io_store_status(h.store, &status);
    CHECK(status.refused == VSR_IO_STORE_NOT_REFUSED);
    harness_close();
}

/* A log that is both damaged and of other options is refused: the operator
 * brings the options back before the damage is judged. */
static void test_refuse_before_damage(void)
{
    struct config c = plain_config();
    struct config other;
    struct vsr_id x = {0x51, 1};
    uint64_t sequence;

    /* Sequence 5 was acknowledged durable, as record 6 says, and is
     * damaged; what is left holds more ops than max_entries. */
    harness_open(&c);
    harness_start(VSR_START_NEW);
    plain_run(6, 5);
    disk_image[txns[5].file_offset + txns[5].bytes - 8] ^= 1;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    other = c;
    other.max_entries = 5;
    expect_refused(&other, VSR_START_RECOVER, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
    expect_refused(&c, VSR_START_NEW, VSR_IO_STORE_REFUSED_USED);
    /* No segment is whole either. */
    other = c;
    other.segment_bytes *= 2;
    memset(disk_image + slot_offset(0), 0, (size_t)c.segment_bytes);
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
    expect_refused(&other, VSR_START_RECOVER,
                   VSR_IO_STORE_REFUSED_SEGMENT_BYTES);
    /* Cut behind the first superblock, and within it. */
    disk.size = BLOCK;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
    expect_refused(&other, VSR_START_RECOVER,
                   VSR_IO_STORE_REFUSED_SEGMENT_BYTES);
    disk.size = BLOCK - 1;
    expect_damaged(&other, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
    CHECK(disk.reads == 0);
    harness_close();
    /* The record of the TRIM is gone: the log as the start segment's header
     * has it names ops no record holds, and more than max_entries. */
    c = script_config(VSR_IO_SYNC_FDATASYNC);
    c.segments = c.max_segments = 2;
    sequence = advanced_log(&c);
    disk_image[txns[sequence - 1].file_offset] ^= 1;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    c.max_entries = 4;
    expect_refused(&c, VSR_START_RECOVER, VSR_IO_STORE_REFUSED_MAX_ENTRIES);
    harness_close();
    /* The start slot's header is damaged, a later one is above a limit. */
    c = script_config(VSR_IO_SYNC_FDATASYNC);
    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_WITNESS));
    store_run(txn_append(2, 1, 8));
    store_run(txn_publish(3, x, 1));
    (void)fill_slot(4);
    disk_image[slot_offset(0)] ^= 1;
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
    limits.manifest_bytes = 15;
    expect_refused(&c, VSR_START_RECOVER, VSR_IO_STORE_REFUSED_LIMITS);
    harness_close();
}

/* Behind a damaged record the sweep finds one above the record limit. Its
 * header is checksummed, so what it says was durable raises the floor; its
 * length isn't trusted to lead anywhere, so the sweep goes on right behind
 * the header, where the record that says so may be. */
static void test_long_record_floor(void)
{
    for (uint32_t variant = 0; variant < 3; ++variant) {
        struct vsr_limits written;
        struct config c;
        uint64_t bytes;

        limits = default_limits;
        set_record_limits();
        written = limits;
        c = plain_config();
        harness_open(&c);
        harness_start(VSR_START_NEW);
        store_run(txn_identity(1, VSR_MEMBER_FULL));
        store_run(txn_append(2, 1, 8));
        store_run(txn_append(3, 1, 8));
        for (uint64_t sequence = 4; sequence < 6; ++sequence) {
            if (variant == sequence - 3) { /* Says 3 was durable. */
                uint64_t op = submit_sync(sequence - 1);

                harness_run();
                expect_completion(op, VSR_IO_OK);
            }
            store_run(sequence == 4 ? txn_append(4, 4, 768)
                                    : txn_append(5, 1, 8));
        }
        bytes = txns[5].bytes;
        if (variant != 1) { /* There only the long one says so. */
            memcpy(disk_image + txns[4].file_offset + 512,
                   disk_image + txns[5].file_offset, bytes);
        }
        memset(disk_image + txns[5].file_offset, 0, bytes);
        disk_image[txns[3].file_offset + txns[3].bytes - 8] ^= 1;
        limits = record_limits(txns[4].bytes - 8);
        if (variant == 0) {
            expect_recovered(&c, 2); /* Nothing says so: a torn tail. */
        } else {
            expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
        }
        limits = written;
        harness_close();
    }
}

/* A log whose recovered row the core would not start from is damaged, found
 * before anything is written: here the checkpoint isn't committed. */
static void test_recover_bad_row(void)
{
    struct config c = plain_config();
    struct vsr_id x = {0x51, 1};
    struct txn *t;

    harness_open(&c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, VSR_MEMBER_WITNESS));
    store_run(txn_append(2, 2, 8));
    t = txn_begin(3);
    txn_checkpoint(t, x, 1);
    txn_add(t, VSR_STORE_PUBLISH_CHECKPOINT, 0, 1, &t->checkpoint);
    store_run(txn_finish(t));
    expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_REFUSED);
    harness_close();
}

/* -------------------------------------------------------------------------
 * Setting a log aside (store-open.md)
 * ---------------------------------------------------------------------- */

/* A log of three records, both its superblocks damaged. */
static void damage_log(const struct config *c)
{
    harness_open(c);
    harness_start(VSR_START_NEW);
    plain_run(3, c->durability == VSR_DURABLE ? 3 : 0);
    disk_crash(false);
    disk_image[16] ^= 1;
    disk_image[BLOCK + 16] ^= 1;
    memcpy(disk_flushed, disk_image, sizeof(disk_flushed));
}

/* A flipped bit in both superblocks and one clients file, in each sync mode
 * and durability mode: the records in their order, and the status. */
static void test_aside_records(void)
{
    static const uint8_t aside[] = {
        VSR_IO_SQE_GETDENTS, VSR_IO_SQE_RENAMEAT, /* The clients file. */
        VSR_IO_SQE_GETDENTS, VSR_IO_SQE_GETDENTS, /* Nothing left. */
        VSR_IO_SQE_CLOSE,    VSR_IO_SQE_RENAMEAT,
        VSR_IO_SQE_FSYNC,    VSR_IO_SQE_OPENAT,
    };
    static unsigned char image[DISK_BYTES];

    for (uint32_t variant = 0; variant < 4; ++variant) {
        struct config c = plain_config();
        struct vsr_io_store_status status;
        char name[DISK_NAME];
        uint64_t size;
        uint64_t op;
        uint32_t at;

        c.sync_mode =
            (variant & 1) != 0 ? VSR_IO_SYNC_DSYNC : VSR_IO_SYNC_FDATASYNC;
        c.durability = (variant & 2) != 0 ? VSR_REPLICATED : VSR_DURABLE;
        damage_log(&c);
        memcpy(image, disk_image, sizeof(image));
        size = disk.size;
        disk_add(clients_names[0], DT_REG, 7);
        harness_open_keep(&c, true);
        op = open_load(VSR_START_RECOVER);
        for (at = open_next(); h.store->damaged == 0; at = open_next()) {
            harness_complete(at);
        }
        for (uint32_t i = 0; i < ARRAY_COUNT(aside); ++i) {
            CHECK(h.pending[at].sqe.opcode == aside[i]);
            CHECK(h.store->state ==
                  (i < 7 ? VSR_IO_STORE_SETTING_ASIDE : VSR_IO_STORE_CREATING));
            if (i == 1 || i == 5) {
                /* What the rename has done is in the status once it has. */
                CHECK(h.store->aside_files == i / 5);
            }
            h.store->status_changed = 0;
            harness_complete(at);
            /* The whole pass and the log's rename say what they changed. */
            CHECK(h.store->status_changed == (i == 3 || i == 5 ? 1u : 0u));
            if (i == 6) {
                expect_completion(op, VSR_IO_NOT_FOUND);
            } else {
                expect_no_completion();
            }
            at = open_next();
        }
        CHECK(h.pending[at].sqe.opcode == VSR_IO_SQE_FALLOCATE);
        harness_complete(at);
        harness_run();
        expect_no_completion();
        CHECK(h.store->state == VSR_IO_STORE_READY);
        vsr_io_store_status(h.store, &status);
        CHECK(status.damaged == VSR_IO_STORE_DAMAGED_LOG);
        CHECK(status.aside_files == 2 && status.aside[0] == disk_suffix());
        for (uint32_t i = 1; i < VSR_IO_STORE_ASIDE; ++i) {
            CHECK(status.aside[i] == 0);
        }
        CHECK(status.error == 0 && status.waiting == 0);
        expect_log_aside(image, size);
        CHECK(snprintf(name, sizeof(name), "%s%s", clients_names[0],
                       disk.suffix) < (int)sizeof(name));
        CHECK(disk_find(name) != NULL && disk_find(name)->content == 7);
        CHECK(disk.files_count == 2);
        harness_close();
    }
}

/* Superblocks whole but for what no store writes: a zero where none is, a
 * start slot outside the file. */
static void test_aside_fields(void)
{
    for (uint32_t field = 0; field < 4; ++field) {
        struct config c = plain_config();
        struct vsr_io_wire_superblock superblock;

        harness_open(&c);
        harness_start(VSR_START_NEW);
        plain_run(3, 3);
        read_superblock(0, &superblock);
        switch (field) {
        case 0:
            superblock.start_segment = 0;
            break;
        case 1:
            superblock.generation = 0;
            break;
        case 2:
            superblock.slots = 0;
            break;
        default:
            superblock.start_slot = superblock.slots;
            break;
        }
        for (uint32_t copy = 0; copy < 2; ++copy) {
            superblock.revision++;
            vsr_io_codec_put_superblock(&superblock, disk_image + copy * BLOCK,
                                        BLOCK);
        }
        expect_damaged(&c, VSR_IO_STORE_DAMAGED_LOG, VSR_IO_CORRUPT);
        harness_close();
    }
}

/* The new log is damaged too: another suffix, and what the first one named
 * stays. With more suffixes than the status has room for it has the first
 * ones, and counts every file. */
static void test_aside_twice(void)
{
    struct config c = plain_config();
    struct vsr_io_store_status status;
    char first[DISK_NAME];
    uint64_t suffix;
    static unsigned char image[DISK_BYTES];

    damage_log(&c);
    memcpy(image, disk_image, sizeof(image));
    disk_add(clients_names[0], DT_REG, 7);
    recover_aside(&c);
    memcpy(first, disk.suffix, sizeof(first));
    suffix = disk_suffix();
    harness_close();
    disk_image[16] ^= 1;
    disk_image[BLOCK + 16] ^= 1;
    disk_add(clients_names[0], DT_REG, 8);
    recover_aside(&c);
    CHECK(strcmp(first, disk.suffix) != 0);
    vsr_io_store_status(h.store, &status);
    CHECK(status.damaged == VSR_IO_STORE_DAMAGED_LOG);
    CHECK(status.aside_files == 4 && disk_count(file_aside) == 4);
    CHECK((status.aside[0] == suffix && status.aside[1] == disk_suffix()) ||
          (status.aside[1] == suffix && status.aside[0] == disk_suffix()));
    CHECK(status.aside[2] == 0);
    for (uint32_t i = 0; i < 4; ++i) {
        const struct disk_file *file = &disk.files[i];
        bool old = strcmp(strchr(file->name, '.'), first) == 0;

        if (file->is_log == 0) {
            CHECK(file->content == (old ? 7u : 8u));
        } else if (old) {
            CHECK(memcmp(aside_images[file->content], image, DISK_BYTES) == 0);
        }
    }
    harness_close();
    for (uint32_t i = 0; i < VSR_IO_STORE_ASIDE; ++i) {
        char name[DISK_NAME];

        CHECK(snprintf(name, sizeof(name), "log.%016x", i + 1u) ==
              (int)sizeof("log.") + 15);
        disk_add(name, DT_REG, 20 + i);
    }
    disk.exists = disk.exists_media = false;
    disk_add(clients_names[0], DT_REG, 9);
    recover_aside(&c);
    vsr_io_store_status(h.store, &status);
    CHECK(status.aside_files == 4 + VSR_IO_STORE_ASIDE + 1);
    for (uint32_t i = 0; i < VSR_IO_STORE_ASIDE; ++i) {
        CHECK(status.aside[i] != 0);
        for (uint32_t j = 0; j < i; ++j) {
            CHECK(status.aside[i] != status.aside[j]);
        }
    }
    harness_close();
}

/* No log: the clients files left are set aside as a damaged one's; without
 * any, nothing is, whatever was before. */
static void test_aside_no_log(void)
{
    struct config c = plain_config();

    for (uint32_t files = 0; files < 3; ++files) {
        struct vsr_io_store_status status;
        uint32_t kept = files == 0 ? 1 : 0;

        harness_open(&c);
        for (uint32_t i = 0; i < files; ++i) {
            disk_add(clients_names[i], DT_REG, i);
        }
        if (kept != 0) {
            disk_add("log.00000000000000ab", DT_REG, 3);
        }
        recover_aside(&c);
        vsr_io_store_status(h.store, &status);
        CHECK(status.damaged == (files == 0 ? VSR_IO_STORE_NOT_DAMAGED
                                            : VSR_IO_STORE_DAMAGED_LOG));
        CHECK(status.aside_files == files + kept && disk.renames == files);
        CHECK(status.aside[0] == (files == 0 ? 0xAB : disk_suffix()));
        CHECK(disk_count(file_aside) == files + kept);
        harness_close();
    }
}

/* More files than a listing's buffer holds, or than a short read returns,
 * among names that aren't the store's, with renames that move the entries
 * not yet read: all of the store's move and nothing else does. */
static void test_aside_listing(void)
{
    static const char *const others[] = {
        "log.old",
        "log.0123456789ABCDEF",
        "log.0123456789abcde",
        "log.0123456789abcdef0",
        "log.0000000000000000",
        "log2",
        "log-0123456789abcdef",
        ".0123456789abcdef",
        "clients-xyz",
        "clients-",
        "clients-0000000000000051000000000000000",
        "clients-000000000000005100000000000000012",
        "clients-000000000000005A0000000000000001",
        "clients-00000000000000510000000000000001.tmp",
        "clients-00000000000000510000000000000001.old",
        "x",
    };
    struct config c = plain_config();

    for (uint32_t entries = 0; entries < 4; ++entries) {
        struct vsr_io_store_status status;
        uint32_t ours = entries == 0 ? 600 : 10;

        damage_log(&c);
        for (uint32_t i = 0; i < ours; ++i) {
            char name[DISK_NAME];

            CHECK(snprintf(name, sizeof(name), "clients-%016x%016x", i, 7u) ==
                  40);
            if (i < ARRAY_COUNT(others)) {
                disk_add(others[i], DT_REG, 1000 + i);
            }
            disk_add(name, DT_REG, i);
        }
        for (uint32_t i = ours; i < ARRAY_COUNT(others); ++i) {
            disk_add(others[i], DT_REG, 1000 + i);
        }
        disk_add("clients-000000000000000000000000000000d1", DT_DIR, 2000);
        disk_add("log.00000000000000d1", DT_DIR, 2001);
        disk_add(clients_names[1], DT_REG, 2002); /* Moves at the first. */
        disk.list_entries = entries;
        recover_aside(&c);
        if (entries == 0) {
            CHECK(disk.listings > 4); /* Not one read a pass. */
        }
        vsr_io_store_status(h.store, &status);
        CHECK(status.aside_files == ours + 2 && disk.renames == ours + 2);
        CHECK(status.aside[0] == disk_suffix() && status.aside[1] == 0);
        CHECK(disk_count(file_aside) == ours + 2);
        for (uint32_t i = 0; i < ARRAY_COUNT(others); ++i) {
            CHECK(disk_find(others[i]) != NULL &&
                  disk_find(others[i])->content == 1000 + i);
        }
        CHECK(disk_find("clients-000000000000000000000000000000d1") != NULL);
        CHECK(disk_find("log.00000000000000d1") != NULL);
        harness_close();
    }
}

/* A disk full of files set aside: the load has its answer, the creation
 * waits with the delay doubling to 1 s while the files come and go and the
 * listing with them, and the status follows. One more unlinked makes room. */
static void test_aside_no_room(void)
{
    struct config c = plain_config();
    struct record creates = {VSR_IO_SQE_OPENAT, 2};
    struct vsr_io_store_status status;
    uint64_t delay = 10 * WAIT_MS;
    uint64_t last = 0;
    uint64_t op;

    damage_log(&c);
    disk_add(clients_names[0], DT_REG, 7);
    disk.list_entries = 2;
    disk.full_at = 2;
    harness_open_keep(&c, true);
    op = open_load(VSR_START_RECOVER);
    for (uint32_t round = 0; round < 12;) {
        uint32_t files = disk_count(file_aside);

        harness_poll();
        if (!vsr_io_store_waiting(h.store)) {
            uint32_t at;

            CHECK(harness_prepare() == 1);
            at = pending_first();
            if (record_equal(creates, record_of(&h.pending[at].sqe))) {
                CHECK(round == 0 || h.now - last == delay);
                if (round > 0) {
                    delay = delay < 500 * WAIT_MS ? 2 * delay : 1000 * WAIT_MS;
                }
            }
            harness_complete(at);
            vsr_io_store_status(h.store, &status);
            CHECK(round == 0 || status.waiting == ENOSPC);
            continue;
        }
        vsr_io_store_status(h.store, &status);
        CHECK(status.waiting == ENOSPC && status.error == 0);
        CHECK(status.damaged == VSR_IO_STORE_DAMAGED_LOG);
        CHECK(status.aside_files == files && status.aside[0] != 0);
        CHECK(h.store->state == VSR_IO_STORE_CREATING);
        if (round == 0) {
            expect_completion(op, VSR_IO_NOT_FOUND);
            CHECK(status.aside_files == 2 && status.aside[0] == disk_suffix());
        }
        expect_no_completion();
        last = h.now;
        h.now = vsr_io_store_deadline(h.store);
        round++;
        /* The directory is another one at each round. */
        if (round % 3 == 0) {
            disk_unlink("log.00000000000000aa");
            disk_unlink("clients-xyz");
        } else if (round % 3 == 1) {
            disk_add("clients-xyz", DT_REG, 30);
        } else {
            disk_add("log.00000000000000aa", DT_REG, 31);
        }
    }
    CHECK(delay == 1000 * WAIT_MS && disk.full_rounds == 12);
    {
        char name[DISK_NAME];

        CHECK(snprintf(name, sizeof(name), "log%s", disk.suffix) <
              (int)sizeof(name));
        disk_unlink(name);
    }
    h.store->status_changed = 0;
    harness_run();
    CHECK(h.store->state == VSR_IO_STORE_READY && h.store->status_changed == 1);
    vsr_io_store_status(h.store, &status);
    CHECK(status.waiting == 0 && status.error == 0);
    CHECK(status.aside_files == 1 && status.aside[0] == disk_suffix());
    CHECK(status.damaged == VSR_IO_STORE_DAMAGED_LOG);
    CHECK(disk_count(file_aside) == 1);
    expect_no_completion();
    harness_close();
}

/* A stop at each record of setting a log aside and of the creation after it,
 * issued, applied or completed, the crash keeping all the names, none, or
 * one of two changed: the next start, and one more, end NOT_FOUND and READY,
 * and each file of the damaged log is in the directory with its bytes. */
static void test_aside_crash(void)
{
    static const enum names names[] = {NAMES_LOST, NAMES_KEPT, NAMES_LOG_LOST,
                                       NAMES_LOG_KEPT};
    static unsigned char image[DISK_BYTES];

    for (uint32_t variant = 0; variant < 5; ++variant) {
        struct config c = plain_config();
        uint32_t stops = 0;
        bool over = false;

        for (uint32_t stop = 0; !over; ++stop) {
            const struct vsr_loaded *loaded = NULL;
            uint32_t lease = NONE;
            uint32_t found = 0;
            uint32_t logs = 0;

            damage_log(&c);
            memcpy(image, disk_image, sizeof(image));
            disk_add(clients_names[0], DT_REG, 1);
            disk_add(clients_names[1], DT_REG, 2);
            disk.list_entries = 3;
            harness_open_keep(&c, true);
            (void)open_load(VSR_START_RECOVER);
            for (uint32_t i = 0; i <= stop; i += 3) {
                int32_t result = 0;
                uint32_t at = open_next();

                if (at == NONE) {
                    over = true;
                    break;
                }
                if (i + 1 <= stop) {
                    CHECK(disk_apply(&h.pending[at].sqe, &result));
                }
                if (i + 2 <= stop) {
                    harness_complete_with(at, result);
                }
            }
            if (variant < 4) {
                disk_crash_names(names[variant]);
            } else {
                disk_process_crash(); /* The machine goes at the next stop. */
            }
            for (uint32_t i = 0; i < 2; ++i) {
                harness_open_keep(&c, true);
                CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
                      VSR_IO_NOT_FOUND);
                CHECK(h.store->state == VSR_IO_STORE_READY);
                disk_crash_names(NAMES_LOST);
            }
            for (uint32_t i = 0; i < disk.files_count; ++i) {
                const struct disk_file *file = &disk.files[i];

                CHECK(file_aside(file));
                if (file->is_log == 0) {
                    found |= file->content;
                } else if (memcmp(aside_images[file->content], image,
                                  DISK_BYTES) == 0) {
                    logs++;
                }
            }
            CHECK(found == 3 && logs == 1 && disk.files_count == 3);
            stops++;
        }
        CHECK(stops > 3 * 20);
    }
}

/* Each record that sets a log aside: one that fails of a shortage is made
 * again after the delay, the next one too; any other error ends the start
 * FAILED, and so does a stop while it waits, CANCELLED. */
static void test_aside_errors(void)
{
    for (uint32_t variant = 0; variant < 3; ++variant) {
        struct config c = plain_config();
        bool over = false;
        uint32_t tried = 0;

        for (uint32_t fail = 0; !over; ++fail) {
            uint64_t op;
            uint32_t at;
            struct record record;

            damage_log(&c);
            disk_add(clients_names[0], DT_REG, 7);
            harness_open_keep(&c, true);
            op = open_load(VSR_START_RECOVER);
            for (at = open_next(); h.store->damaged == 0; at = open_next()) {
                harness_complete(at);
            }
            for (uint32_t i = 0; i < fail; ++i) {
                harness_complete(at);
                at = open_next();
            }
            if (h.store->state != VSR_IO_STORE_SETTING_ASIDE) {
                over = true;
                harness_run();
                harness_close();
                continue;
            }
            tried++;
            record = record_of(&h.pending[at].sqe);
            harness_complete_with(at, variant == 0 ? -EIO : -ENOMEM);
            if (variant == 0) {
                CHECK(h.store->state == VSR_IO_STORE_FAILED);
                CHECK(h.store->error == -EIO);
                expect_completion(op, VSR_IO_FAILED);
                expect_no_completion();
                CHECK(harness_prepare() == 0);
                harness_close();
                continue;
            }
            CHECK(h.store->waiting == ENOMEM);
            if (variant == 1) {
                h.replica->stopping = 1;
                harness_poll();
                CHECK(h.store->state == VSR_IO_STORE_FAILED);
                expect_completion(op, VSR_IO_CANCELLED);
                CHECK(vsr_io_store_close(h.store) == VSR_OK);
                harness_close();
                continue;
            }
            harness_poll();
            CHECK(vsr_io_store_deadline(h.store) == h.now + 10 * WAIT_MS);
            h.now = vsr_io_store_deadline(h.store);
            at = open_next();
            CHECK(record_equal(record, record_of(&h.pending[at].sqe)));
            harness_complete(at);
            CHECK(h.store->waiting == 0 &&
                  h.store->waits[VSR_IO_STORE_WAIT_OPEN].delay_ns == 0);
            harness_run();
            expect_completion(op, VSR_IO_NOT_FOUND);
            CHECK(h.store->state == VSR_IO_STORE_READY);
            CHECK(disk_count(file_aside) == 2);
            harness_close();
        }
        CHECK(tried == 7);
    }
}

/* All that a start read of a log it sets aside is forgotten, though it had
 * replayed the whole of it, its clients file damaged: the store is the one a
 * start without any log has, but for what the status says. */
static void test_aside_forgets(void)
{
    static struct vsr_io_store empty;
    static struct vsr_io_segment segments[64];
    static struct vsr_io_op_ref ops[4096];
    static struct vsr_io_client clients[64];
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);
    struct vsr_io_store *store;

    for (uint32_t damaged = 0; damaged < 2; ++damaged) {
        harness_open(&c);
        if (damaged != 0) {
            harness_start(VSR_START_NEW);
            script_run(1, 14);
            feeds_reset();
            disk_crash(false);
            harness_open_keep(&c, true);
        }
        store = h.store;
        (void)open_load(VSR_START_RECOVER);
        if (damaged != 0) {
            harness_run();
            CHECK(vsr_io_store_base_wanted(store, NULL, NULL));
            CHECK(store->log_end > 1 && store->clients_count > 0);
        }
        if (damaged != 0) {
            feed_base();
        }
        harness_run();
        CHECK(store->state == VSR_IO_STORE_READY);
        CHECK(store->damaged == (damaged != 0 ? VSR_IO_STORE_DAMAGED_CLIENTS
                                              : VSR_IO_STORE_NOT_DAMAGED));
        CHECK(store->clients_count == 0 && store->clients_completed == 0);
        /* What tells the two starts apart. */
        store->damaged = 0;
        store->aside_files = 0;
        memset(store->aside, 0, sizeof(store->aside));
        store->aside_suffix = 0;
        store->aside_stage = 0;
        memset(&store->listing, 0, sizeof(store->listing));
        store->status_changed = 0;
        store->generation = 0;
        /* Read only as far as a count or a state says, which are compared. */
        memset(store->trims, 0, sizeof(store->trims));
        store->base_op = 0;
        store->base_kind = 0;
        memset(&store->base_id, 0, sizeof(store->base_id));
        store->base_sequence = 0;
        CHECK(c.max_segments <= ARRAY_COUNT(segments));
        CHECK(c.max_entries <= ARRAY_COUNT(ops));
        CHECK(store->clients_capacity <= ARRAY_COUNT(clients));
        if (damaged == 0) {
            empty = *store;
            memcpy(segments, store->segments,
                   c.max_segments * sizeof(segments[0]));
            memcpy(ops, store->ops, c.max_entries * sizeof(ops[0]));
            memcpy(clients, store->clients,
                   store->clients_capacity * sizeof(clients[0]));
        } else {
            CHECK(memcmp(&empty, store, sizeof(empty)) == 0);
            CHECK(memcmp(segments, store->segments,
                         c.max_segments * sizeof(segments[0])) == 0);
            CHECK(memcmp(ops, store->ops, c.max_entries * sizeof(ops[0])) == 0);
            CHECK(memcmp(clients, store->clients,
                         store->clients_capacity * sizeof(clients[0])) == 0);
        }
        harness_close();
    }
}

/* -------------------------------------------------------------------------
 * Strays (store-open.md)
 * ---------------------------------------------------------------------- */

/* What the directory holds beside the log of a checkpoint X: X's clients file,
 * one of Y, a fetch's temporary ones, and what no start may touch. */
static const struct {
    const char *name;
    uint8_t type;
    bool stray;
} stray_files[] = {
    {"clients-ffffffffffffffff0123456789abcdef", DT_REG, true},
    {"clients-ffffffffffffffff0123456789abcdef.0123456789abcdef", DT_REG,
     false},
    {"clients-00000000000000530000000000000001.tmp", DT_UNKNOWN, true},
    {"clients-000000000000000000000000000000d1", DT_DIR, false},
    {"clients-00000000000000510000000000000001.tmp", DT_REG, true},
    {"clients-00000000000000510000000000000001.old", DT_REG, false},
    {"clients-00000000000000000000000000000000", DT_UNKNOWN, true},
    {"clients-xyz", DT_REG, false},
    {"log.00000000000000ab", DT_REG, false},
};
#define STRAYS 4u

/* A log of three records on media, with the checkpoint X (clients_names[0])
 * or without any, and the files. */
static void stray_log(const struct config *c, uint32_t role, bool anchored)
{
    const struct vsr_id x = {0x51, 1};
    uint64_t op;

    harness_open(c);
    harness_start(VSR_START_NEW);
    store_run(txn_identity(1, role));
    if (anchored) {
        (void)feed_of(x, true);
        store_run(txn_restore(2, x, 5, role));
    } else {
        store_run(txn_append(2, 1, 50));
    }
    op = submit_sync(2);
    harness_run();
    expect_completion(op, VSR_IO_OK);
    harness_close();
    disk_crash(false);
    disk_add(clients_names[0], DT_REG, 100);
    for (uint32_t i = 0; i < ARRAY_COUNT(stray_files); ++i) {
        disk_add(stray_files[i].name, stray_files[i].type, i);
    }
}

/* The directory after a start: the strays gone, or there still, and every
 * other file the one it was. */
static void expect_strays(bool gone, bool kept)
{
    uint32_t files = kept ? 1 : 0;

    CHECK((disk_find(clients_names[0]) != NULL) == kept);
    for (uint32_t i = 0; i < ARRAY_COUNT(stray_files); ++i) {
        const struct disk_file *file = disk_find(stray_files[i].name);

        CHECK((file != NULL) == (!stray_files[i].stray || !gone));
        CHECK(file == NULL || file->content == i);
        files += file != NULL ? 1 : 0;
    }
    CHECK(disk.files_count == files);
}

/* RECOVER of a whole log, in both sync modes and with listings of any length:
 * the strays go, after the log's last record and before the directory's FSYNC
 * (the disk model checks that the recovered prefix is on media by then). The
 * file of the checkpoint stays, but a WITNESS needs none and a log without a
 * checkpoint names none. The next start finds nothing to unlink. */
static void test_stray_unlink(void)
{
    for (uint32_t variant = 0; variant < 24; ++variant) {
        struct config c = script_config(
            (variant & 1) != 0 ? VSR_IO_SYNC_DSYNC : VSR_IO_SYNC_FDATASYNC);
        uint32_t which = variant >> 1 & 3;
        bool kept = which == 0;
        uint32_t unlinks = STRAYS + (kept ? 0 : 1);

        if (which == 3) {
            continue;
        }
        stray_log(&c, which == 1 ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL,
                  which != 2);
        disk.list_entries = variant >> 3;
        for (uint32_t start = 0; start < 2; ++start) {
            struct vsr_io_store_status status;
            uint32_t lease = NONE;
            uint8_t last = VSR_IO_SQE_NOP;
            uint64_t op;

            disk_crash(false);
            harness_open_keep(&c, true);
            op = open_load(VSR_START_RECOVER);
            for (;;) {
                uint32_t at;

                harness_poll();
                if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
                    CHECK(kept && disk.listings == 0);
                    feed_base();
                }
                at = open_next();
                if (at == NONE) {
                    break;
                }
                CHECK(last != VSR_IO_SQE_FSYNC || disk.dir_flushes == 0);
                last = h.pending[at].sqe.opcode;
                CHECK(h.store->state == VSR_IO_STORE_RECOVERING ||
                      last == VSR_IO_SQE_OPENAT);
                harness_complete(at);
            }
            CHECK(last == VSR_IO_SQE_FSYNC && disk.dir_flushes == 1);
            CHECK(h.store->state == VSR_IO_STORE_READY);
            CHECK(expect_loaded(op, VSR_IO_OK, &lease)->sequence == 2);
            release_lease(lease);
            CHECK(disk.unlinks == (start == 0 ? unlinks : 0));
            expect_strays(true, kept);
            vsr_io_store_status(h.store, &status);
            CHECK(status.error == 0 && status.waiting == 0);
            CHECK(status.damaged == VSR_IO_STORE_NOT_DAMAGED);
            CHECK(status.aside_files == 2);
            disk_crash_names(NAMES_LOST);
            expect_strays(true, kept);
        }
        harness_close();
    }
}

/* RECOVER over more strays than a listing's buffer holds, and an empty log. */
static void test_stray_many(void)
{
    struct config c = plain_config();

    harness_open(&c);
    harness_start(VSR_START_NEW);
    harness_close();
    disk_crash(false);
    for (uint32_t i = 0; i < 600; ++i) {
        char name[DISK_NAME];

        CHECK(snprintf(name, sizeof(name), "clients-%016x%016x%s", i, 7u,
                       i % 3 == 0 ? ".tmp" : "") < (int)sizeof(name));
        disk_add(name, DT_REG, i);
    }
    harness_open_keep(&c, true);
    (void)harness_start(VSR_START_RECOVER);
    CHECK(disk.unlinks == 600 && disk.files_count == 0);
    harness_close();
}

/* An unlink that fails of no shortage is ignored: each stray is tried once
 * when every one fails, the store is READY, and the next start unlinks them.
 * One that fails once is tried again in the pass that follows the others. One
 * that a shortage stops waits for it, and then may fail all the same. */
static void test_stray_errors(void)
{
    static const int32_t errors[] = {-EACCES, -EPERM, -EROFS, -EIO, -ENOENT};
    const struct record unlink = {VSR_IO_SQE_UNLINKAT, 0};
    struct config c = script_config(VSR_IO_SYNC_FDATASYNC);

    for (uint32_t e = 0; e < ARRAY_COUNT(errors); ++e) {
        for (uint32_t variant = 0; variant < 3; ++variant) {
            const struct vsr_loaded *loaded = NULL;
            struct vsr_io_store_status status;
            uint32_t lease = NONE;
            uint64_t start;

            stray_log(&c, VSR_MEMBER_FULL, true);
            disk.list_entries = 3;
            disk.faults[variant == 2 ? 1 : 0] =
                (struct record_fault){unlink, variant == 1 ? 1 : 64, errors[e]};
            if (variant == 2) {
                disk.faults[0] = (struct record_fault){unlink, 2, -ENOMEM};
            }
            harness_open_keep(&c, true);
            start = h.now;
            CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
                  VSR_IO_OK);
            release_lease(lease);
            CHECK(h.now - start == (variant == 2 ? 30 * WAIT_MS : 0));
            vsr_io_store_status(h.store, &status);
            CHECK(status.error == 0 && status.waiting == 0);
            CHECK(status.aside_files == 2 && disk.dir_flushes == 1);
            if (variant != 1) {
                CHECK(disk.faults[variant == 2 ? 1 : 0].times == 64 - STRAYS);
                CHECK(disk.unlinks == 0);
            }
            expect_strays(variant == 1, true);
            store_run(txn_hard(3, VSR_MEMBER_FULL));
            disk_crash(false);
            harness_open_keep(&c, true);
            CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
                  VSR_IO_OK);
            CHECK(loaded->sequence == 3);
            release_lease(lease);
            expect_strays(true, true);
            harness_close();
        }
    }
}

/* A stop at each record of a RECOVER that unlinks strays, issued, applied or
 * completed, the crash losing the unlinks no FSYNC covers, keeping them, or of
 * the process alone: the next start recovers the same row and unlinks the
 * rest. */
static void test_stray_crash(void)
{
    static const uint8_t sync_modes[2] = {VSR_IO_SYNC_FDATASYNC,
                                          VSR_IO_SYNC_DSYNC};

    for (uint32_t variant = 0; variant < 6; ++variant) {
        struct config c = script_config(sync_modes[variant % 2]);
        uint32_t partial = 0;
        bool over = false;

        for (uint32_t stop = 0; !over; ++stop) {
            const struct vsr_loaded *loaded = NULL;
            uint32_t lease = NONE;
            uint32_t left;

            stray_log(&c, VSR_MEMBER_FULL, true);
            disk.list_entries = 4;
            harness_open_keep(&c, true);
            (void)open_load(VSR_START_RECOVER);
            for (uint32_t i = 0; i <= stop; i += 3) {
                int32_t result = 0;
                uint32_t at;

                harness_poll();
                if (vsr_io_store_base_wanted(h.store, NULL, NULL)) {
                    feed_base();
                }
                at = open_next();
                if (at == NONE) {
                    over = true;
                    break;
                }
                if (i + 1 <= stop) {
                    CHECK(disk_apply(&h.pending[at].sqe, &result));
                }
                if (i + 2 <= stop) {
                    harness_complete_with(at, result);
                }
            }
            if (variant / 2 == 2) {
                disk_process_crash();
                disk.writes = disk.flushes = disk.dir_flushes = 0;
            } else {
                disk_crash_names(variant / 2 == 0 ? NAMES_LOST : NAMES_KEPT);
            }
            left = 0;
            for (uint32_t i = 0; i < ARRAY_COUNT(stray_files); ++i) {
                left += stray_files[i].stray &&
                                disk_find(stray_files[i].name) != NULL
                            ? 1
                            : 0;
            }
            partial += left > 0 && left < STRAYS ? 1 : 0;
            for (uint32_t i = 0; i < 2; ++i) {
                harness_open_keep(&c, true);
                CHECK(harness_recover(VSR_START_RECOVER, &loaded, &lease) ==
                      VSR_IO_OK);
                CHECK(loaded->sequence == 2);
                release_lease(lease);
                CHECK(disk.unlinks == (i == 0 ? left : 0));
                expect_strays(true, true);
                disk_crash_names(NAMES_LOST);
            }
            harness_close();
        }
        CHECK((partial > 0) == (variant / 2 != 0));
    }
}

/* NEW and JOIN over the files of an earlier store are refused, without a log,
 * with a log.tmp that a creation left and with a log that has no record, and
 * change nothing. What is no store's, or the temporary file of a fetch or of
 * a creation, refuses nothing and stays. */
static void test_refuse_files(void)
{
    static const struct {
        const char *name;
        uint8_t type;
        uint32_t aside; /* Files set aside. */
        bool refused;
    } cases[] = {
        {"clients-00000000000000510000000000000001", DT_REG, 0, true},
        {"clients-00000000000000510000000000000001", DT_UNKNOWN, 0, true},
        {"clients-00000000000000510000000000000001.0123456789abcdef", DT_REG, 1,
         true},
        {"log.0123456789abcdef", DT_REG, 1, true},
        {"clients-00000000000000510000000000000001.tmp", DT_REG, 0, false},
        {"clients-00000000000000510000000000000001.old", DT_REG, 0, false},
        {"clients-00000000000000510000000000000001", DT_DIR, 0, false},
        {"log.0123456789abcdef", DT_DIR, 0, false},
        {"log.old", DT_REG, 0, false},
    };
    static const uint32_t modes[2] = {VSR_START_NEW, VSR_START_JOIN};
    static unsigned char image[DISK_BYTES];
    static struct disk before;

    for (uint32_t variant = 0; variant < 12; ++variant) {
        struct config c = plain_config();
        uint32_t found = variant >> 1 & 3; /* Nothing, log.tmp, or the log. */

        if (found == 3) {
            continue;
        }
        c.sync_mode = variant >= 8 ? VSR_IO_SYNC_DSYNC : VSR_IO_SYNC_FDATASYNC;
        for (uint32_t i = 0; i < ARRAY_COUNT(cases); ++i) {
            const struct vsr_loaded *loaded = NULL;
            struct vsr_io_store_status status;
            uint32_t lease = NONE;
            int32_t ended;

            harness_open(&c);
            if (found == 2) {
                harness_start(VSR_START_NEW);
            }
            harness_close();
            disk_crash(false);
            disk.tmp = disk.tmp_media = found == 1;
            /* The last of several reads has the entry. */
            for (uint32_t other = 0; other < 5; ++other) {
                char name[DISK_NAME];

                CHECK(snprintf(name, sizeof(name), "other-%u", other) == 7);
                disk_add(name, DT_REG, 50 + other);
            }
            disk_add(cases[i].name, cases[i].type, 7);
            disk.list_entries = 2;
            before = disk;
            memcpy(image, disk_image, sizeof(image));
            harness_open_keep(&c, true);
            ended = harness_recover(modes[variant & 1], &loaded, &lease);
            vsr_io_store_status(h.store, &status);
            CHECK(status.error == 0 && status.waiting == 0);
            CHECK(status.damaged == VSR_IO_STORE_NOT_DAMAGED);
            CHECK(status.aside_files == cases[i].aside);
            CHECK(status.aside[0] ==
                  (cases[i].aside != 0 ? UINT64_C(0x0123456789abcdef) : 0));
            CHECK(disk.unlinks == 0 && disk.renames == 0);
            CHECK(memcmp(disk.files, before.files, sizeof(disk.files)) == 0);
            if (!cases[i].refused) {
                CHECK(ended == VSR_IO_NOT_FOUND);
                CHECK(h.store->state == VSR_IO_STORE_READY);
                CHECK(status.refused == VSR_IO_STORE_NOT_REFUSED);
                CHECK(disk.exists && !disk.tmp);
                store_run(txn_identity(1, VSR_MEMBER_FULL));
                harness_close();
                continue;
            }
            CHECK(ended == VSR_IO_REFUSED);
            CHECK(status.refused == VSR_IO_STORE_REFUSED_USED);
            CHECK(h.store->state == VSR_IO_STORE_FAILED);
            CHECK(h.store->status_changed == 1);
            CHECK(disk.writes == 0 && disk.fallocates == 0);
            CHECK(disk.flushes == 0 && disk.dir_flushes == 0);
            CHECK(disk.exists == before.exists && disk.tmp == before.tmp);
            CHECK(disk.size == before.size);
            CHECK(memcmp(disk_image, image, sizeof(image)) == 0);
            harness_close();
        }
    }
}

/* Names the test that fails; VSR_STORE_TEST in the environment runs
 * only the test of that name. */
#define RUN(test)                                                              \
    do {                                                                       \
        const char *only = getenv("VSR_STORE_TEST");                           \
                                                                               \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            fprintf(stderr, "store: %s\n", #test);                             \
            limits = default_limits;                                           \
            test();                                                            \
        }                                                                      \
    } while (0)

/* The recovery fuzzer includes this file and names the entry point
 * itself; libFuzzer owns main there. */
#ifndef VSR_STORE_TESTS_MAIN
#define VSR_STORE_TESTS_MAIN main
#endif

/* With a seed on the command line, one walk of that seed in each durability
 * mode (and an optional byte count) instead of the tests. */
int VSR_STORE_TESTS_MAIN(int argc, char **argv)
{
    uint64_t header_bytes;
    uint64_t max_record;

    derive(&header_bytes, &max_record);
    printf("store: header %" PRIu64 " bytes, record limit %" PRIu64 "\n",
           header_bytes, max_record);
    if (argc > 1) {
        uint64_t seed = strtoull(argv[1], NULL, 0);
        size_t size = argc > 2 ? (size_t)strtoul(argv[2], NULL, 0) : WALK_BYTES;

        walk_seeded(seed, size, VSR_DURABLE);
        walk_seeded(seed, size, VSR_REPLICATED);
        return 0;
    }
    RUN(test_check);
    RUN(test_costs);
    RUN(test_check_room);
    RUN(test_room_cases);
    RUN(test_room_held);
    RUN(test_room_fits);
    RUN(test_create);
    RUN(test_create_failures);
    RUN(test_create_crash);
    RUN(test_create_leftover);
    RUN(test_create_two_slots);
    RUN(test_open_no_slot);
    RUN(test_recover_names);
    RUN(test_recover_unsynced_name);
    RUN(test_recover_missing);
    RUN(test_open_existing);
    RUN(test_store_packs);
    RUN(test_write_behind);
    RUN(test_sync_fdatasync);
    RUN(test_sync_dsync);
    RUN(test_sync_delay);
    RUN(test_segments);
    RUN(test_growth);
    RUN(test_wrap);
    RUN(test_hot_lease_holds_no_store);
    RUN(test_idle_superblock);
    RUN(test_replicated_flush);
    RUN(test_replicated_deadlines);
    RUN(test_write_error);
    RUN(test_media);
    RUN(test_close);
    RUN(test_empty_index);
    RUN(test_index_ops);
    RUN(test_index_full);
    RUN(test_truncate_waits_for_versions);
    RUN(test_load_cold);
    RUN(test_load_hot_copy);
    RUN(test_load_hot_waits);
    RUN(test_load_empty_no_slab);
    RUN(test_clients);
    RUN(test_floor);
    RUN(test_free_segments);
    RUN(test_capture_base);
    RUN(test_state_headers);
    RUN(test_full_state);
    RUN(test_restart_promise_regression);
    RUN(test_restart_survived_outside_log);
    RUN(test_restart_invalid_partial);
    RUN(test_bad_descriptor);
    RUN(test_recovery_reclaims);
    RUN(test_append_again);
    RUN(test_append_again_refused);
    RUN(test_restore_bases);
    RUN(test_restore_guards);
    RUN(test_restore_reuses_positions);
    RUN(test_empty_restore_superblock);
    RUN(test_again_recovers);
    RUN(test_again_recovers_later_first);
    RUN(test_recover_prefixes);
    RUN(test_recover_prefixes_dsync);
    RUN(test_recover_torn);
    RUN(test_recover_floor);
    RUN(test_replicated_damage);
    RUN(test_recover_stale);
    RUN(test_recover_superblocks);
    RUN(test_recover_reread);
    RUN(test_recover_modes);
    RUN(test_recover_splice);
    RUN(test_wrap_seal);
    RUN(test_wrap_exact);
    RUN(test_freeing_flush);
    RUN(test_reclaim_media);
    RUN(test_base_pending);
    RUN(test_client_freed);
    RUN(test_recover_restart_hard);
    RUN(test_client_newer);
    RUN(test_client_base_moved);
    RUN(test_base_staged);
    RUN(test_restore_two_histories);
    RUN(test_walk);
    RUN(test_walk_bounds);
    RUN(test_review_create_error);
    RUN(test_review_idle_flush);
    RUN(test_review_full_segment);
    RUN(test_fault_classes);
    RUN(test_open_shortages);
    RUN(test_open_delays);
    RUN(test_open_unreadable);
    RUN(test_open_errors);
    RUN(test_open_stop);
    RUN(test_open_base_retry);
    RUN(test_review_recovery_crash);
    RUN(test_review_unreplayed_op);
    RUN(test_review_base_lowering);
    RUN(test_short_superblock_create);
    RUN(test_short_superblock_recovery);
    RUN(test_short_superblock_growth);
    RUN(test_short_superblock_idle);
    RUN(test_short_superblock_freeing);
    RUN(test_write_again);
    RUN(test_write_order);
    RUN(test_flush_again);
    RUN(test_flush_delays);
    RUN(test_freeing_flush_again);
    RUN(test_flush_ring);
    RUN(test_write_behind_failing);
    RUN(test_growth_again);
    RUN(test_growth_dropped);
    RUN(test_store_waits_for_slot);
    RUN(test_slot_frees_alone);
    RUN(test_room_spares_flush);
    RUN(test_growth_ahead);
    RUN(test_waiting_order);
    RUN(test_stop_last_try);
    RUN(test_load_again);
    RUN(test_load_fails);
    RUN(test_load_stop);
    RUN(test_load_no_base);
    RUN(test_load_hot_passes_failing);
    RUN(test_load_hot_passes_reading);
    RUN(test_load_hot_turns_cold);
    RUN(test_waiting_order_reads);
    RUN(test_review_scan_gap);
    RUN(test_review_successor_rules);
    RUN(test_review_header_floor);
    RUN(test_review_short_file);
    RUN(test_review_seal_wrap);
    RUN(test_review_freeing_dirty);
    RUN(test_review_descriptor_overlap);
    RUN(test_refuse_options);
    RUN(test_refuse_identity);
    RUN(test_refuse_used);
    RUN(test_refuse_counts);
    RUN(test_refuse_content);
    RUN(test_refuse_headers);
    RUN(test_refuse_base);
    RUN(test_refuse_before_damage);
    RUN(test_long_record_floor);
    RUN(test_recover_bad_row);
    RUN(test_aside_records);
    RUN(test_aside_fields);
    RUN(test_aside_twice);
    RUN(test_aside_no_log);
    RUN(test_aside_listing);
    RUN(test_aside_no_room);
    RUN(test_aside_crash);
    RUN(test_aside_errors);
    RUN(test_aside_forgets);
    RUN(test_stray_unlink);
    RUN(test_stray_many);
    RUN(test_stray_errors);
    RUN(test_stray_crash);
    RUN(test_refuse_files);
    printf("store: ok\n");
    return 0;
}
