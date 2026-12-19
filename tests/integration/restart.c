/* fork and waitpid under -std=c11. */
#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include "io/codec.h"
#include "io/engine.h"
#include "lib/check.h"
#include "lib/io_world.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * A crashed member always starts again, whatever its crash left of its files
 * (docs/design/io/store-open.md): whole groups over the simulation, in both
 * durability modes, on disks that keep nothing a crash finds unsynced.
 *
 * - damage: a member of three crashes, loses or damages one kind of file and
 *   starts with RECOVER. It gets back to NORMAL with the group's state, the
 *   group makes new checkpoints, and the same happens once more. Each kind of
 *   file, for a backup and for the primary.
 * - options: a member starts with one option changed that the log was written
 *   under. The start is refused, names the option and leaves every file as it
 *   was, so the old options bring the member back.
 * - alone: a group of one with a damaged log, in its superblocks or in a
 *   record below the durable floor, has no peer to recover from. It stays up
 *   in RECOVERING, and stops when told to.
 * - no_room: a member whose disk can't hold a second log waits for room, says
 *   so, and goes on once the files set aside are gone.
 * - donor_refuses: no donor answers a member without its log, for more fetches
 *   than its new log has room for records. It keeps trying, stores nothing
 *   after the first record, and is back once the donor serves.
 * - restarts: a member with a log starts again and again while the group has
 *   nothing to commit. What a start stores doesn't depend on the log, and the
 *   results are still there for a request that comes again.
 * - two_of_five: two members of five lose their state at once. No request that
 *   was answered is lost, even when two of the other three crash next.
 *
 * - restart_histories: isolated stores boot in different restart numbers.
 *   Digests and replies agree through the reported prefix, not after it.
 *
 * The oracle for the files set aside reads the whole directory after the crash
 * and the damage, and again once the member is back: each file of the store is
 * there under the suffix the status names, byte for byte, and so is each one
 * set aside before. That of the state is the harness's history (W1 to W3, W7).
 *
 * IOW_TEST=name runs one test; IOW_SEED=n shifts every seed; IOW_TRACE=1
 * prints the simulation's trace. A failure names the case.
 */

#define FILES 32u
#define SUFFIX_BYTES 16u
#define FLUSH_NS (20 * IOW_MS)
#define SETTLE_NS (5 * FLUSH_NS) /* All is on media, the durable floor too. */
#define WAIT_NS (20000 * IOW_MS)

static const uint32_t durabilities[2] = {VSR_DURABLE, VSR_REPLICATED};

static uint64_t seed_base;
static char running[128]; /* The case under way. */

static void aborted(int signal_number)
{
    (void)signal_number;
    fprintf(stderr, "restart: failed in: %s\n", running);
}

static const char *durability_name(uint32_t durability)
{
    return durability == VSR_DURABLE ? "durable" : "replicated";
}

/* -------------------------------------------------------------------------
 * The world
 * ---------------------------------------------------------------------- */

/* A crash loses every write and name that no fsync covered. Small records
 * make small segments, so a short run fills several. */
static void open_world(uint32_t nodes, uint64_t seed, uint32_t durability)
{
    struct vsr_sim_faults faults;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = 1000;
    faults.disk.latency_max_ns = 20000;
    faults.disk.fsync_min_ns = 1000;
    faults.disk.fsync_max_ns = 50000;
    faults.network.delay_min_ns = 1000;
    faults.network.delay_max_ns = 50000;
    faults.network.stall_reset_ns = 100 * IOW_MS;
    faults.network.connect_timeout_ns = 100 * IOW_MS;
    iow_open_sim(nodes, seed_base * 1000u + seed, &faults);
    iow.durability = durability;
    iow.store.flush_interval_ns = FLUSH_NS;
    iow.limits.batch_entries = 2;
    iow.limits.message_bytes = 1024;
    iow.io_limits.links = 16;
}

static struct iow_group open_group(uint32_t count)
{
    struct iow_group g = iow_group_open(count, iow_cluster(1));

    for (uint32_t i = 0; i < count; ++i) {
        iow_sync_root(g.apps[i]->node);
        g.apps[i]->fetch_by_stream = true;
    }
    return g;
}

static void wait_for(iow_predicate until, void *ctx)
{
    if (!iow_run_until(until, ctx, WAIT_NS)) {
        for (uint32_t i = 0; i < iow.nodes; ++i) {
            if (iow.node[i].open) {
                iow_dump_node(&iow.node[i]);
            }
        }
        CHECK(false);
    }
}

static struct vsr_status core_status(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core;
}

static struct vsr_io_store_status store_status(const struct iow_app *app)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store;
}

/* Every member that is up is NORMAL and has applied what the primary
 * committed. */
static bool group_even(void *ctx)
{
    struct iow_group *g = ctx;
    const struct iow_app *primary = iow_group_primary(g);

    return iow_group_normal(g) && primary != NULL &&
           iow_group_applied(g, core_status(primary).committed);
}

/* ...and all of them have one state, the history's. */
static void check_even(struct iow_group *g)
{
    const struct iow_app *primary;

    wait_for(group_even, g);
    primary = iow_group_primary(g);
    for (uint32_t i = 0; i < g->count; ++i) {
        const struct iow_app *app = g->apps[i];
        uint64_t digest = 0;

        if (app == NULL || !app->attached) {
            continue;
        }
        CHECK(app->applied_op == primary->applied_op);
        CHECK(app->digest == primary->digest);
        CHECK(iow_history_at(app->options.core.cluster,
                             core_status(app).restart, app->applied_op,
                             &digest));
        CHECK(app->digest == digest);
        CHECK(app->failed_ns == 0);
    }
}

struct anchored {
    const struct iow_group *g;
    uint64_t above;
};

static bool group_anchored(void *ctx)
{
    const struct anchored *want = ctx;

    for (uint32_t i = 0; i < want->g->count; ++i) {
        const struct iow_app *app = want->g->apps[i];

        if (app != NULL && app->attached &&
            core_status(app).checkpoint_op <= want->above) {
            return false;
        }
    }
    return true;
}

/* Every member checkpoints above what any of them had, commits a little more
 * and has it all on media. */
static void checkpoint_group(struct iow_group *g)
{
    struct anchored want = {g, 0};

    for (uint32_t i = 0; i < g->count; ++i) {
        uint64_t op = core_status(g->apps[i]).checkpoint_op;

        want.above = op > want.above ? op : want.above;
    }
    iow_group_commit(g, 6);
    wait_for(group_even, g);
    for (uint32_t i = 0; i < g->count; ++i) {
        iow_core_event(g->apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
    }
    wait_for(group_anchored, &want);
    iow_group_commit(g, 5);
    iow_run_for(SETTLE_NS);
}

static bool another_primary(void *ctx)
{
    return iow_group_primary(ctx) != NULL;
}

/* Cuts off one primary after another until `app` is the primary, or isn't. */
static void set_primary(struct iow_group *g, const struct iow_app *app,
                        bool primary)
{
    for (uint32_t i = 0; i < 2 * g->count; ++i) {
        struct iow_group rest = *g;
        const struct iow_app *now;

        wait_for(group_even, g);
        now = iow_group_primary(g);
        if ((now == app) == primary) {
            return;
        }
        for (uint32_t k = 0; k < rest.count; ++k) {
            if (rest.apps[k] == now) {
                rest.apps[k] = NULL;
            }
        }
        vsr_sim_isolate(iow.sim, now->node->index, 1);
        wait_for(another_primary, &rest);
        vsr_sim_isolate(iow.sim, now->node->index, 0);
    }
    CHECK(false);
}

/* The options `app` started with, for a RECOVER under a fresh incarnation. */
static void recover_options(struct iow_app *app)
{
    iow_replica_options(app, app->options.core.cluster,
                        app->options.core.replica, app->seed.count,
                        VSR_START_RECOVER, 0);
}

static void recover(struct iow_app *app)
{
    recover_options(app);
    CHECK(iow_attach_with(app->node, 0) == app);
}

/* -------------------------------------------------------------------------
 * The files
 * ---------------------------------------------------------------------- */

struct file {
    char name[VSR_SIM_NAME_BYTES];
    uint64_t size;
    unsigned char *bytes;
};

/* A replica's directory, with every byte. */
struct files {
    uint32_t count;
    struct file file[FILES];
};

static void file_path(const struct iow_app *app, const char *name, char *path,
                      size_t size)
{
    int written = snprintf(path, size, "%s/%s", app->path, name);

    CHECK(written > 0 && (size_t)written < size);
}

static void read_files(const struct iow_app *app, struct files *out)
{
    const uint32_t node = app->node->index;

    memset(out, 0, sizeof(*out));
    CHECK(vsr_sim_dir_count(iow.sim, node, app->path, &out->count) == 0);
    CHECK(out->count <= FILES);
    for (uint32_t i = 0; i < out->count; ++i) {
        struct file *f = &out->file[i];
        char path[640];
        size_t read = 0;

        CHECK(vsr_sim_dir_entry(iow.sim, node, app->path, i, f->name,
                                sizeof(f->name), &f->size) == 0);
        f->bytes = malloc(f->size + 1);
        CHECK(f->bytes != NULL);
        file_path(app, f->name, path, sizeof(path));
        CHECK(vsr_sim_file_read(iow.sim, node, path, 0, f->bytes, f->size,
                                &read) == 0);
        CHECK(read == f->size);
    }
}

static void free_files(struct files *files)
{
    for (uint32_t i = 0; i < files->count; ++i) {
        free(files->file[i].bytes);
    }
    memset(files, 0, sizeof(*files));
}

static const struct file *find_file(const struct files *files, const char *name)
{
    for (uint32_t i = 0; i < files->count; ++i) {
        if (strcmp(files->file[i].name, name) == 0) {
            return &files->file[i];
        }
    }
    return NULL;
}

static bool same_file(const struct file *a, const struct file *b)
{
    return a != NULL && b != NULL && a->size == b->size &&
           memcmp(a->bytes, b->bytes, a->size) == 0;
}

/* The suffix of a file set aside, NULL for any other file. */
static const char *aside_suffix(const char *name)
{
    const char *dot = strrchr(name, '.');

    if (dot == NULL || strlen(dot + 1) != SUFFIX_BYTES ||
        strspn(dot + 1, "0123456789abcdef") != SUFFIX_BYTES) {
        return NULL;
    }
    return dot + 1;
}

static bool clients_name(const char *name)
{
    return strncmp(name, "clients-", 8) == 0 && strchr(name, '.') == NULL;
}

static uint32_t count_aside(const struct files *files)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < files->count; ++i) {
        count += aside_suffix(files->file[i].name) != NULL ? 1 : 0;
    }
    return count;
}

/* No file changed, came or went. */
static void check_untouched(const struct iow_app *app,
                            const struct files *before)
{
    struct files after;

    read_files(app, &after);
    CHECK(after.count == before->count);
    for (uint32_t i = 0; i < before->count; ++i) {
        CHECK(same_file(&before->file[i],
                        find_file(&after, before->file[i].name)));
    }
    free_files(&after);
}

/* The files that the start found in `before` are kept: those of the store
 * under the one suffix the status names that no file had, and those that had
 * one already under their own. `starts` counts the starts that set files
 * aside, this one included: the status names them all. */
static void check_kept(const struct iow_app *app, const struct files *before,
                       uint32_t starts)
{
    const struct vsr_io_store_status store = store_status(app);
    struct files after;
    char suffix[SUFFIX_BYTES + 1] = "";
    uint32_t moved = 0;

    for (uint32_t i = 0; i < VSR_IO_STORE_ASIDE; ++i) {
        char text[SUFFIX_BYTES + 1];
        bool known = false;

        CHECK((store.aside[i] != 0) == (i < starts));
        if (store.aside[i] == 0) {
            break;
        }
        (void)snprintf(text, sizeof(text), "%016" PRIx64, store.aside[i]);
        for (uint32_t k = 0; k < before->count; ++k) {
            const char *old = aside_suffix(before->file[k].name);

            known = known || (old != NULL && strcmp(old, text) == 0);
        }
        if (!known) {
            CHECK(suffix[0] == '\0');
            memcpy(suffix, text, sizeof(suffix));
        }
    }
    CHECK(suffix[0] != '\0');
    read_files(app, &after);
    for (uint32_t i = 0; i < before->count; ++i) {
        const struct file *f = &before->file[i];
        char name[VSR_SIM_NAME_BYTES + SUFFIX_BYTES + 2];

        if (strcmp(f->name, "log") == 0 || clients_name(f->name)) {
            (void)snprintf(name, sizeof(name), "%s.%s", f->name, suffix);
            moved++;
        } else {
            CHECK(aside_suffix(f->name) != NULL);
            (void)snprintf(name, sizeof(name), "%s", f->name);
        }
        if (!same_file(f, find_file(&after, name))) {
            fprintf(stderr, "%s is not kept as %s\n", f->name, name);
            CHECK(false);
        }
    }
    CHECK(moved > 0);
    CHECK(count_aside(&after) == count_aside(before) + moved);
    CHECK(store.aside_files == count_aside(&after));
    free_files(&after);
}

/* -------------------------------------------------------------------------
 * The damage
 * ---------------------------------------------------------------------- */

enum kind {
    KIND_SUPERBLOCKS,
    KIND_SEGMENT,
    KIND_RECORD,
    KIND_LOG_MISSING,
    KIND_CLIENTS,
    KIND_CLIENTS_MISSING,
    KIND_IMAGE,
    KIND_IMAGE_MISSING,
    KINDS
};

static const char *const kind_names[KINDS] = {
    "superblocks",  "segment header",       "record", "log missing",
    "clients file", "clients file missing", "image",  "image missing"};

static const uint32_t kind_damage[KINDS] = {
    VSR_IO_STORE_DAMAGED_LOG,     VSR_IO_STORE_DAMAGED_LOG,
    VSR_IO_STORE_DAMAGED_LOG,     VSR_IO_STORE_DAMAGED_LOG,
    VSR_IO_STORE_DAMAGED_CLIENTS, VSR_IO_STORE_DAMAGED_CLIENTS,
    VSR_IO_STORE_DAMAGED_IMAGE,   VSR_IO_STORE_DAMAGED_IMAGE};

static void corrupt(const struct iow_app *app, const char *name,
                    uint64_t offset, size_t size)
{
    char path[640];

    file_path(app, name, path, sizeof(path));
    CHECK(vsr_sim_file_corrupt(iow.sim, app->node->index, path, offset, size) ==
          0);
}

static void remove_file(const struct iow_app *app, const char *name)
{
    char path[640];

    file_path(app, name, path, sizeof(path));
    iow_unlink(app->node, path);
}

/* The byte of the log where its start segment is, from the newer superblock.
 * `first` is that of the segment's first record, `below` whether that record is
 * at or below the superblock's durable floor. */
static uint64_t start_segment(const struct iow_app *app, uint64_t *first,
                              bool *below)
{
    const uint32_t block = app->options.store.block_bytes;
    struct vsr_io_wire_superblock newest;
    struct vsr_io_wire_segment segment;
    struct vsr_io_wire_record record;
    struct files files;
    const struct file *log;
    uint64_t slot;

    memset(&newest, 0, sizeof(newest));
    read_files(app, &files);
    log = find_file(&files, "log");
    CHECK(log != NULL && log->size > 2 * (uint64_t)block);
    for (uint32_t copy = 0; copy < 2; ++copy) {
        struct vsr_io_wire_superblock found;

        if (vsr_io_codec_get_superblock(log->bytes + (size_t)copy * block,
                                        block, &found) == VSR_OK &&
            found.revision > newest.revision) {
            newest = found;
        }
    }
    CHECK(newest.revision != 0 && newest.start_segment != 0);
    slot = 2 * (uint64_t)block + newest.start_slot * newest.segment_bytes;
    *first = slot + (uint64_t)newest.header_blocks * block;
    CHECK(*first + sizeof(record) <= log->size);
    memcpy(&segment, log->bytes + slot, sizeof(segment));
    CHECK(segment.magic == VSR_IO_SEGMENT_MAGIC &&
          segment.segment == newest.start_segment);
    memcpy(&record, log->bytes + *first, sizeof(record));
    CHECK(record.magic == VSR_IO_RECORD_MAGIC &&
          record.sequence == segment.last_sequence + 1);
    *below = record.sequence <= newest.durable_floor;
    free_files(&files);
    return slot;
}

/* Damages a crashed member's files and gives the node a new engine. `anchor`
 * is the checkpoint its log names. A file is unlinked once the node is up
 * again: the simulation unlinks through an executor. */
static void damage(struct iow_app *app, uint32_t kind, struct vsr_id anchor)
{
    char clients[VSR_IO_CLIENTS_NAME_BYTES];
    uint64_t first = 0;
    uint64_t at;
    bool below = false;

    CHECK(app->node->crashed && (anchor.hi != 0 || anchor.lo != 0));
    vsr_io_codec_clients_name(anchor, clients);
    switch (kind) {
    case KIND_SUPERBLOCKS:
        corrupt(app, "log", 0, 8);
        corrupt(app, "log", app->options.store.block_bytes, 8);
        break;
    case KIND_SEGMENT:
        corrupt(app, "log", start_segment(app, &first, &below), 1);
        break;
    case KIND_RECORD:
        (void)start_segment(app, &first, &below);
        CHECK(below);
        at = first + sizeof(struct vsr_io_wire_record);
        corrupt(app, "log", at, 1);
        break;
    case KIND_CLIENTS:
        corrupt(app, clients, sizeof(struct vsr_io_wire_clients_header), 1);
        break;
    case KIND_IMAGE:
        iow_image_fault(app, anchor, VSR_IO_CORRUPT);
        break;
    case KIND_IMAGE_MISSING:
        iow_image_fault(app, anchor, VSR_IO_NOT_FOUND);
        break;
    default:
        break;
    }
    iow_restart(app->node);
    if (kind == KIND_LOG_MISSING) {
        remove_file(app, "log");
    } else if (kind == KIND_CLIENTS_MISSING) {
        remove_file(app, clients);
    }
}

/* -------------------------------------------------------------------------
 * Each kind of file, twice
 * ---------------------------------------------------------------------- */

/* The member crashes with its files damaged and comes back. `alone`: the
 * group elects and commits without it first. */
static void damage_restart(struct iow_group *g, struct iow_app *app,
                           uint32_t kind, bool alone, uint32_t starts)
{
    const struct vsr_id anchor = app->replica->store.anchor.id;
    struct vsr_io_store_status store;
    char clients[VSR_IO_CLIENTS_NAME_BYTES];
    struct files before;

    vsr_io_codec_clients_name(anchor, clients);
    iow_crash(app->node);
    if (alone) {
        iow_group_commit(g, 5);
    }
    damage(app, kind, anchor);
    read_files(app, &before);
    CHECK((find_file(&before, "log") != NULL) == (kind != KIND_LOG_MISSING));
    CHECK((find_file(&before, clients) != NULL) ==
          (kind != KIND_CLIENTS_MISSING));
    recover(app);
    check_even(g);
    iow_group_commit(g, 3);
    check_even(g);
    store = store_status(app);
    CHECK(store.damaged == kind_damage[kind]);
    CHECK(store.refused == VSR_IO_STORE_NOT_REFUSED);
    CHECK(store.waiting == 0 && store.error == 0);
    check_kept(app, &before, starts);
    free_files(&before);
}

/* Readies the member for its crash, in its role and with all it has on media,
 * on a log that no start recovered. */
static void prepare(struct iow_group *g, struct iow_app *app, bool primary)
{
    checkpoint_group(g);
    CHECK(app->recovered_sequence == 0);
    set_primary(g, app, primary);
    iow_run_for(SETTLE_NS);
}

static void damage_case(uint32_t kind, bool primary, uint32_t durability)
{
    struct iow_group g;
    struct iow_app *app;

    (void)snprintf(running, sizeof(running), "damage: %s, %s, %s",
                   kind_names[kind], primary ? "primary" : "backup",
                   durability_name(durability));
    open_world(3, 1 + kind, durability);
    g = open_group(3);
    app = g.apps[kind % 3];
    prepare(&g, app, primary);
    damage_restart(&g, app, kind, false, 1);
    prepare(&g, app, primary);
    damage_restart(&g, app, kind, true, 2);
    iow_group_close(&g);
    iow_close();
}

static void test_damage(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        for (uint32_t kind = 0; kind < KINDS; ++kind) {
            damage_case(kind, false, durabilities[d]);
            damage_case(kind, true, durabilities[d]);
        }
    }
}

/* -------------------------------------------------------------------------
 * Each option that shapes the log
 * ---------------------------------------------------------------------- */

struct option_case {
    const char *name;
    uint32_t refused; /* enum vsr_io_store_refusal */
};

static const struct option_case option_cases[] = {
    {"cluster", VSR_IO_STORE_REFUSED_CLUSTER},
    {"replica", VSR_IO_STORE_REFUSED_REPLICA},
    {"durability", VSR_IO_STORE_REFUSED_DURABILITY},
    {"block_bytes", VSR_IO_STORE_REFUSED_BLOCK_BYTES},
    {"segment_bytes", VSR_IO_STORE_REFUSED_SEGMENT_BYTES},
    {"manifest_bytes", VSR_IO_STORE_REFUSED_HEADER_BLOCKS},
    {"max_segments", VSR_IO_STORE_REFUSED_MAX_SEGMENTS},
    {"max_entries", VSR_IO_STORE_REFUSED_MAX_ENTRIES},
    {"max_clients", VSR_IO_STORE_REFUSED_MAX_CLIENTS},
    {"result_bytes", VSR_IO_STORE_REFUSED_LIMITS},
};

static void change_option(struct vsr_io_replica_options *o, uint32_t refused)
{
    struct vsr_io_store_options *store = &o->store;

    /* The ring is no part of the log. It has to hold the larger records and
     * headers that some of the changes allow. */
    store->cache_bytes *= 2;
    switch (refused) {
    case VSR_IO_STORE_REFUSED_CLUSTER:
        o->core.cluster = iow_cluster(2);
        break;
    case VSR_IO_STORE_REFUSED_REPLICA:
        o->core.replica = o->core.replica % o->core.seed->count + 1;
        break;
    case VSR_IO_STORE_REFUSED_DURABILITY:
        o->core.durability =
            o->core.durability == VSR_DURABLE ? VSR_REPLICATED : VSR_DURABLE;
        break;
    case VSR_IO_STORE_REFUSED_BLOCK_BYTES:
        store->block_bytes /= 2;
        break;
    case VSR_IO_STORE_REFUSED_SEGMENT_BYTES:
        store->segment_bytes += 2 * (uint64_t)store->block_bytes;
        break;
    case VSR_IO_STORE_REFUSED_HEADER_BLOCKS:
        o->core.limits.manifest_bytes += 3 * (uint64_t)store->block_bytes / 4;
        break;
    case VSR_IO_STORE_REFUSED_MAX_SEGMENTS:
        store->max_segments = store->segments; /* The log grew past them. */
        break;
    case VSR_IO_STORE_REFUSED_MAX_ENTRIES:
        store->max_entries = o->core.limits.batch_entries;
        break;
    case VSR_IO_STORE_REFUSED_MAX_CLIENTS:
        store->max_clients = 3; /* Of the four that commit. */
        break;
    case VSR_IO_STORE_REFUSED_LIMITS:
    default:
        o->core.limits.result_bytes = 4; /* Of 8. */
        break;
    }
}

static bool app_failed(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->failed_ns != 0;
}

static uint64_t log_slots(const struct iow_app *app)
{
    const struct vsr_io_store_options *o = &app->options.store;
    char path[640];
    uint64_t size = 0;

    file_path(app, "log", path, sizeof(path));
    CHECK(vsr_sim_file_size(iow.sim, app->node->index, path, &size) == 0);
    return (size - 2 * (uint64_t)o->block_bytes) / o->segment_bytes;
}

static void option_case(struct iow_group *g, struct iow_app *app,
                        const struct option_case *c)
{
    const struct vsr_id cluster = app->options.core.cluster;
    const uint64_t replica = app->options.core.replica;
    struct files before;

    (void)snprintf(running, sizeof(running), "options: %s, %s", c->name,
                   durability_name(app->options.core.durability));
    iow_crash(app->node);
    read_files(app, &before);
    iow_restart(app->node);
    recover_options(app);
    change_option(&app->options, c->refused);
    (void)iow_attach_with(app->node, 0);
    wait_for(app_failed, app);
    CHECK(app->status.failure.code == VSR_FAILURE_IDENTITY);
    if (store_status(app).refused != c->refused) {
        fprintf(stderr, "refused %u\n", store_status(app).refused);
        CHECK(false);
    }
    check_untouched(app, &before);
    iow_crash(app->node);
    iow_restart(app->node);
    app->options.core.cluster = cluster;
    app->options.core.replica = replica;
    recover(app);
    check_even(g);
    CHECK(app->recovered && app->recovered_sequence > 0);
    CHECK(store_status(app).damaged == VSR_IO_STORE_NOT_DAMAGED);
    CHECK(store_status(app).aside_files == 0);
    /* A restart stores again what the group tells it: without a checkpoint
     * every few of them the log fills. */
    checkpoint_group(g);
    CHECK(log_slots(app) > app->options.store.segments);
    free_files(&before);
}

/* One group for all of them: a checkpoint with four clients, then commands
 * enough for the log to grow. */
static void test_options(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        struct iow_group g;
        struct iow_app *app;

        (void)snprintf(running, sizeof(running), "options: %s",
                       durability_name(durabilities[d]));
        open_world(3, 20 + d, durabilities[d]);
        iow.request_bytes = 256;
        iow.limits.message_bytes = 2048; /* Holds the larger manifest. */
        iow.block_bytes = 1024;          /* Half of it is a block size too. */
        g = open_group(3);
        checkpoint_group(&g);
        app = g.apps[0] == iow_group_primary(&g) ? g.apps[1] : g.apps[0];
        /* Each replicated start fetches: the harness has a node serve only
         * IOW_STREAMS streams. */
        app->fetch_by_stream = false;
        for (uint32_t i = 0; i < 80 && log_slots(app) <= iow.store.segments;
             ++i) {
            iow_group_commit(&g, 4);
        }
        CHECK(log_slots(app) > iow.store.segments);
        iow_run_for(SETTLE_NS);
        for (size_t i = 0; i < sizeof(option_cases) / sizeof(option_cases[0]);
             ++i) {
            option_case(&g, app, &option_cases[i]);
        }
        iow_group_close(&g);
        iow_close();
    }
}

/* -------------------------------------------------------------------------
 * A group of one
 * ---------------------------------------------------------------------- */

static void test_alone(void)
{
    /* Its superblocks, then a record below the floor. */
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t d = i % 2;
        const uint32_t kind = i < 2 ? KIND_SUPERBLOCKS : KIND_RECORD;
        struct iow_group g;
        struct iow_app *app;
        struct vsr_id anchor;
        struct files before;
        struct files kept;

        (void)snprintf(running, sizeof(running), "alone: %s, %s",
                       kind_names[kind], durability_name(durabilities[d]));
        open_world(1, 30 + i, durabilities[d]);
        g = open_group(1);
        app = g.apps[0];
        checkpoint_group(&g);
        iow_run_for(SETTLE_NS);
        anchor = app->replica->store.anchor.id;
        iow_crash(app->node);
        damage(app, kind, anchor);
        read_files(app, &before);
        recover(app);
        iow_run_for(20 * iow.view_timeout_ns);
        CHECK(app->statuses > 0 && app->failed_ns == 0);
        CHECK(core_status(app).state == VSR_STATE_RECOVERING);
        CHECK(core_status(app).failure.code == VSR_FAILURE_NONE);
        CHECK(store_status(app).damaged == VSR_IO_STORE_DAMAGED_LOG);
        CHECK(store_status(app).waiting == 0 && store_status(app).error == 0);
        CHECK(app->commands == 0);
        check_kept(app, &before, 1);
        read_files(app, &kept);
        iow_stop(app);
        iow_detach(app);
        iow_close_node(app->node);
        for (uint32_t k = 0; k < kept.count; ++k) {
            if (aside_suffix(kept.file[k].name) != NULL) {
                struct files after;

                read_files(app, &after);
                CHECK(same_file(&kept.file[k],
                                find_file(&after, kept.file[k].name)));
                free_files(&after);
            }
        }
        free_files(&before);
        free_files(&kept);
        iow_close();
    }
}

/* -------------------------------------------------------------------------
 * No room
 * ---------------------------------------------------------------------- */

static uint64_t disk_bytes(const struct iow_app *app)
{
    struct files files;
    uint64_t bytes = 0;

    read_files(app, &files);
    for (uint32_t i = 0; i < files.count; ++i) {
        bytes += (files.file[i].size + 511) / 512 * 512;
    }
    free_files(&files);
    return bytes;
}

static void test_no_room(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        struct iow_group g;
        struct iow_app *app;
        struct vsr_id anchor;
        struct vsr_sim_faults faults;
        struct files before;
        struct files after;

        (void)snprintf(running, sizeof(running), "no_room: %s",
                       durability_name(durabilities[d]));
        open_world(3, 40 + d, durabilities[d]);
        g = open_group(3);
        app = g.apps[1];
        checkpoint_group(&g);
        anchor = app->replica->store.anchor.id;
        iow_crash(app->node);
        damage(app, KIND_SUPERBLOCKS, anchor);
        read_files(app, &before);
        /* Room for a segment more, where a log has two. The capacity is that
         * of every node: the others have the same files. */
        faults = iow.sim_options.faults;
        faults.disk.capacity_bytes =
            disk_bytes(app) + app->options.store.segment_bytes;
        for (uint32_t i = 0; i < 3; ++i) {
            CHECK(disk_bytes(g.apps[i]) <= disk_bytes(app));
        }
        vsr_sim_set_faults(iow.sim, &faults);
        recover(app);
        iow_run_for(3000 * IOW_MS); /* Longer than the longest delay. */
        CHECK(store_status(app).waiting == ENOSPC);
        CHECK(store_status(app).damaged == VSR_IO_STORE_DAMAGED_LOG);
        CHECK(app->failed_ns == 0 && !iow_app_normal(app));
        check_kept(app, &before, 1);
        read_files(app, &after);
        for (uint32_t i = 0; i < after.count; ++i) {
            if (aside_suffix(after.file[i].name) != NULL) {
                remove_file(app, after.file[i].name);
            }
        }
        check_even(&g);
        iow_group_commit(&g, 3);
        check_even(&g);
        CHECK(store_status(app).waiting == 0);
        CHECK(store_status(app).aside_files == 0);
        CHECK(store_status(app).aside[0] == 0);
        free_files(&before);
        free_files(&after);
        iow_group_close(&g);
        iow_close();
    }
}

/* -------------------------------------------------------------------------
 * A donor that doesn't serve
 * ---------------------------------------------------------------------- */

struct fetched {
    const struct iow_app *app;
    uint64_t count;
};

static bool fetched_or_failed(void *ctx)
{
    const struct fetched *want = ctx;

    return want->app->fetches >= want->count || want->app->failed_ns != 0;
}

static void test_donor_refuses(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        const struct vsr_io_store_options *store;
        struct iow_group g;
        struct iow_app *app;
        struct vsr_id anchor;
        struct files before;
        struct fetched want;

        (void)snprintf(running, sizeof(running), "donor_refuses: %s",
                       durability_name(durabilities[d]));
        open_world(3, 60 + d, durabilities[d]);
        g = open_group(3);
        app = g.apps[1];
        checkpoint_group(&g);
        anchor = app->replica->store.anchor.id;
        iow_crash(app->node);
        damage(app, KIND_SUPERBLOCKS, anchor);
        read_files(app, &before);
        app->fetch_status = VSR_IO_RETRY;
        recover(app);
        /* Each fetch that ends begins the recovery again. There are more of
         * them than the log has blocks, so a record for each would fill it. */
        store = &app->options.store;
        want.app = app;
        want.count =
            store->max_segments * store->segment_bytes / store->block_bytes + 1;
        wait_for(fetched_or_failed, &want);
        CHECK(app->failed_ns == 0 && app->fetches_ok == 0);
        CHECK(core_status(app).state == VSR_STATE_RECOVERING);
        CHECK(core_status(app).stored_sequence == 1);
        CHECK(log_slots(app) < store->max_segments);
        app->fetch_status = VSR_IO_OK;
        check_even(&g);
        check_kept(app, &before, 1);
        iow_group_commit(&g, 3);
        check_even(&g);
        free_files(&before);
        iow_group_close(&g);
        iow_close();
    }
}

/* -------------------------------------------------------------------------
 * Starts with nothing new
 * ---------------------------------------------------------------------- */

struct answered_more {
    const struct iow_app *app;
    uint64_t count;
};

static bool more_answers(void *ctx)
{
    const struct answered_more *want = ctx;

    return want->app->replies_executed >= want->count;
}

/* The last request of each client again, at a primary that executed none of
 * them as one: the world compares the answer with the first. */
static void check_retries(struct iow_app *app)
{
    for (uint64_t client = 1; client <= 4; ++client) {
        struct answered_more want = {app, app->replies_executed + 1};

        (void)iow_request(app, client, iow_last_number(client));
        wait_for(more_answers, &want);
        CHECK(app->last_reply_status == VSR_REPLY_OK);
    }
}

/* Starts a member ten times with `tail` operations since its checkpoint, and
 * returns the STOREs of the last start. */
static uint64_t restarts_case(uint32_t durability, uint32_t tail)
{
    struct iow_group g;
    struct iow_app *app;
    uint64_t stores = 0;
    uint64_t op;

    (void)snprintf(running, sizeof(running), "restarts: %s, %" PRIu32,
                   durability_name(durability), tail);
    open_world(3, 80 + tail, durability);
    g = open_group(3);
    app = g.apps[1];
    checkpoint_group(&g);
    set_primary(&g, app, false);
    iow_group_commit(&g, tail);
    check_even(&g);
    op = app->applied_op;
    for (uint32_t i = 0; i < 10; ++i) {
        uint64_t last = stores;

        iow_run_for(SETTLE_NS);
        iow_crash(app->node);
        iow_restart(app->node);
        recover(app);
        check_even(&g);
        CHECK(app->recovered && app->applied_op == op);
        stores = core_status(app).stored_sequence - app->recovered_sequence;
        /* The first start can take the primary's checkpoint for its own. */
        CHECK(i < 2 || stores == last);
    }
    set_primary(&g, app, true);
    check_retries(app);
    CHECK(app->applied_op == op);
    iow_group_close(&g);
    iow_close();
    return stores;
}

static void test_restarts(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        CHECK(restarts_case(durabilities[d], 0) ==
              restarts_case(durabilities[d], 40));
    }
}

/* -------------------------------------------------------------------------
 * Two members of five
 * ---------------------------------------------------------------------- */

struct answered {
    const struct iow_group *g;
    uint64_t op; /* The last one an answer named. */
};

static bool answers_applied(void *ctx)
{
    const struct answered *want = ctx;

    return iow_group_applied(want->g, want->op);
}

static bool one_more_reply(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->replies_executed > 0;
}

/* Every answer so far gets into the state of every member, once a new primary
 * committed it again, and the last one of each client is given again: the
 * harness compares its op and its result with the first time's (W3). */
static void check_answers(struct iow_group *g)
{
    const uint32_t answers = iow.replies_count;
    struct answered want = {g, 0};
    struct iow_app *primary;

    for (uint32_t i = 0; i < answers; ++i) {
        want.op = iow.replies[i].op > want.op ? iow.replies[i].op : want.op;
    }
    wait_for(answers_applied, &want);
    check_even(g);
    primary = iow_group_primary(g);
    for (uint64_t client = 1; client <= 4; ++client) {
        primary->replies_executed = 0;
        (void)iow_request(primary, client, iow_last_number(client));
        wait_for(one_more_reply, primary);
        CHECK(primary->last_reply_status == VSR_REPLY_OK);
    }
    CHECK(iow.replies_count == answers);
}

static void five_case(uint32_t durability, bool primary)
{
    struct iow_group g;
    struct iow_app *victims[2];
    struct vsr_id anchors[2];
    struct files before[2];
    const uint32_t kinds[2] = {KIND_SUPERBLOCKS, KIND_IMAGE_MISSING};
    uint32_t crashed = 0;

    (void)snprintf(running, sizeof(running), "two_of_five: %s, %s",
                   durability_name(durability),
                   primary ? "the primary and a backup" : "two backups");
    open_world(5, 50 + (primary ? 1u : 0u), durability);
    g = open_group(5);
    checkpoint_group(&g);
    victims[0] = g.apps[0];
    victims[1] = g.apps[1];
    set_primary(&g, victims[0], primary);
    if (iow_group_primary(&g) == victims[1]) {
        victims[1] = g.apps[2];
    }
    iow_run_for(SETTLE_NS);
    /* The last answers may be on no media yet. */
    iow_group_commit(&g, 4);
    for (uint32_t i = 0; i < 2; ++i) {
        anchors[i] = victims[i]->replica->store.anchor.id;
    }
    for (uint32_t i = 0; i < 2; ++i) {
        iow_crash(victims[i]->node);
    }
    for (uint32_t i = 0; i < 2; ++i) {
        damage(victims[i], kinds[i], anchors[i]);
        read_files(victims[i], &before[i]);
        recover(victims[i]);
    }
    check_answers(&g);
    for (uint32_t i = 0; i < 2; ++i) {
        CHECK(store_status(victims[i]).damaged == kind_damage[kinds[i]]);
        check_kept(victims[i], &before[i], 1);
        free_files(&before[i]);
    }
    /* With two of the others down, the answers are with the two that came
     * back and one more. */
    iow_group_commit(&g, 4);
    for (uint32_t i = 0; i < 5 && crashed < 2; ++i) {
        if (g.apps[i] != victims[0] && g.apps[i] != victims[1]) {
            iow_crash(g.apps[i]->node);
            crashed++;
        }
    }
    check_answers(&g);
    for (uint32_t i = 0; i < 5; ++i) {
        if (g.apps[i]->node->crashed) {
            iow_restart(g.apps[i]->node);
            recover(g.apps[i]);
        }
    }
    iow_group_commit(&g, 4);
    check_answers(&g);
    iow_group_close(&g);
    iow_close();
}

static void test_two_of_five(void)
{
    for (uint32_t d = 0; d < 2; ++d) {
        five_case(durabilities[d], false);
        five_case(durabilities[d], true);
    }
}

/* -------------------------------------------------------------------------
 * Restart-number oracles, without running a restart round
 * ---------------------------------------------------------------------- */

enum history_kind { KEEP_PREFIX, CHANGE_PREFIX, SAME_NUMBER, CHANGE_REPORT };

struct seeded_history {
    struct iow_app *app;
    uint64_t through;
};

static bool history_durable(void *ctx)
{
    const struct seeded_history *want = ctx;
    const struct vsr_io_store_status store = store_status(want->app);
    CHECK(store.error == 0);
    return store.durable == want->through;
}

static bool history_replayed(void *ctx)
{
    const struct seeded_history *want = ctx;
    return iow_app_normal(want->app) && want->app->applied_op == want->through;
}

static bool history_held(void *ctx)
{
    const struct iow_app *app = ctx;
    return app->held_apply != 0 && app->status.restart != 0;
}

static struct iow_app *seed_history(uint32_t node, uint32_t restart,
                                    uint64_t survived, bool changed,
                                    bool change_prefix, bool check_copy)
{
    struct iow_node *n = iow_node_open(node);
    struct iow_app *app = iow_attach(n, 0, iow_cluster(1), 1, 1, VSR_START_NEW);
    iow_sync_root(n);
    wait_for(iow_app_normal, app);
    iow_stop(app);

    /* The STOPPED replica's store still handles I/O, but its core no longer
     * steps. Write a settled revision by hand, then discard the engine and
     * boot a real core from the disk. The two stores never talk to each other. */
    const uint64_t view = VSR_VIEW_FIRST(restart);
    const uint64_t end = changed ? 5 : 4;
    const struct vsr_epoch epoch = {&app->seed, NULL, 0, VSR_EPOCH_STEADY, 0};
    const struct vsr_hard_state hard = {.view = view,
                                        .last_normal_view = view,
                                        .committed = end,
                                        .survived = survived,
                                        .epoch = &epoch,
                                        .state = VSR_HARD_NORMAL,
                                        .role = VSR_MEMBER_FULL};
    const struct vsr_span payload[] = {{"body", 4}, {"other", 5}};
    const struct vsr_blob body[] = {{&payload[0], 4, 1, 0},
                                    {&payload[1], 5, 1, 0}};
    struct vsr_entry entries[5];
    for (uint64_t op = 1; op <= end; op++) {
        uint64_t client = op <= 3 ? 1 : (changed && op == 4 ? 3 : 2);
        entries[op - 1] =
            (struct vsr_entry){op,
                               0,
                               op > 3 && changed ? view : 0,
                               {iow_client(client), op <= 3 ? op : 1},
                               VSR_REQUEST_COMMAND,
                               0,
                               &body[change_prefix && op == 3]};
    }
    const struct vsr_change changes[] = {
        {VSR_STORE_APPEND, (uint32_t)end, 1, entries},
        {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store tx = {store_status(app).readable + 1, changes, 2, 0};
    CHECK(vsr_io_store_store(&app->replica->store, 1, &tx) == VSR_OK);
    CHECK(vsr_io_store_sync(&app->replica->store, 2, tx.sequence) == VSR_OK);
    struct seeded_history want = {app, tx.sequence};
    vsr_io_wake(n->io);
    wait_for(history_durable, &want);
    iow_crash(n);
    iow_restart(n);
    recover(app);
    if (check_copy) {
        app->hold_apply = true;
        wait_for(history_held, app);
        uint64_t before, after;
        const struct vsr_id cluster = iow_cluster(1);
        CHECK(app->applied_op == 0);
        CHECK(iow_history_at(cluster, 0, 3, &before));
        CHECK(iow_history_at(cluster, restart, 3, &after));
        CHECK(before == after);
        CHECK(!iow_history_at(cluster, restart, 4, &after));
        app->hold_apply = false;
        iow_complete_held_apply(app);
    }
    want.through = end;
    wait_for(history_replayed, &want);
    CHECK(core_status(app).restart == restart);
    CHECK(core_status(app).survived == survived);
    return app;
}

static void check_histories(enum history_kind kind)
{
    open_world(2, 90 + (uint64_t)kind, VSR_DURABLE);
    iow.limits.batch_entries = 5;
    const bool same = kind == SAME_NUMBER || kind == CHANGE_REPORT;
    struct iow_group g = {.count = 2};
    /* The prefix report can skip numbers. Number 1 is not needed to compare
     * histories 0 and 2, since the recorded origin is 0, not 2 - 1. */
    g.apps[0] =
        seed_history(0, same ? 2 : 0, same ? 3 : 0, false, false, false);
    (void)iow_request(g.apps[0], 1, 3);
    (void)iow_request(g.apps[0], 2, 1);
    struct answered_more want = {g.apps[0], 2};
    wait_for(more_answers, &want);
    g.apps[1] =
        seed_history(1, 2, kind == CHANGE_REPORT ? 2 : 3, kind != CHANGE_REPORT,
                     kind == CHANGE_PREFIX, kind == KEEP_PREFIX);
    want.app = g.apps[1];
    (void)iow_request(g.apps[1], 1, 3);
    (void)iow_request(g.apps[1], 2, 1);
    wait_for(more_answers, &want);
    CHECK(iow.replies_count == 4);
    const struct iow_reply_record *old = NULL, *later = NULL;
    for (uint32_t i = 0; i < iow.replies_count; i++) {
        if (iow.replies[i].client.lo == 2) {
            if (iow.replies[i].restart == 0)
                old = &iow.replies[i];
            else
                later = &iow.replies[i];
        }
    }
    CHECK(old != NULL && later != NULL);
    CHECK(old->op == 4 && later->op == 5 && old->result != later->result);
    iow_check_answers(&g);

    uint64_t before, after;
    const struct vsr_id cluster = iow_cluster(1);
    CHECK(iow_history_at(cluster, 0, 3, &before));
    CHECK(iow_history_at(cluster, 2, 3, &after));
    CHECK(before == after);
    CHECK(iow_history_at(cluster, 0, 4, &before));
    CHECK(iow_history_at(cluster, 2, 4, &after));
    CHECK(before != after);
    CHECK(!iow_history_at(cluster, 0, 5, &before));
    CHECK(iow_history_at(cluster, 2, 5, &after));
    iow_group_close(&g);
    iow_close();
}

static void history_refused(enum history_kind kind, const char *why)
{
    int ends[2], status;
    CHECK(pipe(ends) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(ends[0]);
        CHECK(dup2(ends[1], STDERR_FILENO) == STDERR_FILENO);
        close(ends[1]);
        check_histories(kind);
        _exit(0);
    }
    close(ends[1]);
    char text[1024];
    size_t size = 0;
    while (size < sizeof(text) - 1) {
        const ssize_t n = read(ends[0], text + size, sizeof(text) - 1 - size);
        CHECK(n >= 0);
        if (n == 0)
            break;
        size += (size_t)n;
    }
    text[size] = '\0';
    close(ends[0]);
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT ||
        strstr(text, why) == NULL) {
        fputs(text, stderr);
        CHECK(false);
    }
}

static void test_restart_histories(void)
{
    check_histories(KEEP_PREFIX);
    history_refused(CHANGE_PREFIX, "digest at op 3");
    history_refused(SAME_NUMBER, "digest at op 4");
    history_refused(CHANGE_REPORT, "known->survived == report.survived");
}

int main(void)
{
    const char *only = getenv("IOW_TEST");
    const char *seed_env = getenv("IOW_SEED");

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(signal(SIGABRT, aborted) != SIG_ERR);
    seed_base = seed_env != NULL ? strtoull(seed_env, NULL, 10) : 0;
#define RUN(test)                                                              \
    do {                                                                       \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            test();                                                            \
            printf("%s: ok\n", #test);                                         \
        }                                                                      \
    } while (0)
    RUN(test_damage);
    RUN(test_options);
    RUN(test_alone);
    RUN(test_no_room);
    RUN(test_donor_refuses);
    RUN(test_restarts);
    RUN(test_two_of_five);
    RUN(test_restart_histories);
#undef RUN
    return 0;
}
