#include "config.h"

#include "fuzzy/iocluster.h"

#include "io/codec.h"
#include "io/wire.h"
#include "lib/check.h"
#include "sim/sim.h"
#include "vsr-io.h"
#include "vsr-sim.h"
#include "vsr.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/*
 * Flag 512 of the seeded I/O scheduler (docs/design/iocluster.md "Actions"):
 * damaged or lost files of a member that is down, bit rot on the reads of a
 * member that is up. Each is drawn only where the failure budget lets the
 * member owe a recovery (ioc_may_lose with damage), and after
 * ioc_mark_damage, so that at most f members have damage at once.
 *
 * On a member that is down, one of:
 * - bytes flipped (vsr_sim_file_corrupt) in one or both of its log's
 *   superblocks, in the header of the start segment the newer superblock
 *   names, or in that segment's first record; or in a clients file;
 * - every image its application holds on media lost or damaged
 *   (iow_image_fault, NOT_FOUND or CORRUPT), so the one its log names is;
 * - its log or a clients file removed (iow_unlink) at its next start, between
 *   the node's restart and the attach (ioc.restarting).
 * The start over it sets the files aside (docs/design/io/store-open.md) and
 * the member recovers from its peers; a record above the durable floor is a
 * torn tail instead, and a superblock with a whole twin is no damage at all.
 *
 * On a member that is up: its disk returns rotten blocks (bitrot_ppm, set
 * through ioc_node_disk) for a drawn span of world time; then the member is
 * crashed and started again. A read whose checks catch the rot fails the
 * replica with CORRUPT, which I4 allows a member with damage. A member that
 * something else started again meanwhile has its rot ended then.
 *
 * It counts what it drew, the starts that found damage and came back NORMAL,
 * and the replicas that failed with CORRUPT, as each step's tick sees them,
 * and traces the counts at its stop.
 */

#define DAMAGE_CLIENTS 8u   /* The clients files a draw chooses among. */
#define DAMAGE_ROT_SHIFTS 7 /* bitrot_ppm from 1000000 down to 1000000 >> 6. */
#define DAMAGE_ROT_SPAN 8u  /* A rot's span, in view timeouts, at most. */

enum damage_kind {
    KIND_SUPERBLOCKS,
    KIND_SEGMENT,
    KIND_RECORD,
    KIND_CLIENTS,
    KIND_IMAGE,
    KIND_IMAGE_MISSING,
    KIND_LOG_MISSING,
    KIND_CLIENTS_MISSING,
    KIND_BITROT,
    KINDS
};

static const char *const kind_names[KINDS] = {
    "superblocks",  "segment header",       "record",
    "clients file", "image damaged",        "image missing",
    "log removed",  "clients file removed", "bit rot"};

struct damage_member {
    char remove[VSR_IO_CLIENTS_NAME_BYTES]; /* Unlinked at its next start;
                                               empty: nothing. */
    bool rotting;
    uint32_t rot_incarnation; /* The node's, when the rot began. */
    uint64_t rot_until_ns;
    uint32_t back_at;   /* The incarnation whose NORMAL after damage was
                           counted. */
    uint32_t failed_at; /* The incarnation whose CORRUPT failure was counted. */
};

static struct damage_member members[IOW_NODES];

static struct {
    uint64_t drawn[KINDS];
    uint64_t back;    /* Starts that found damage and came back NORMAL. */
    uint64_t aside;   /* Of those, the ones with files set aside. */
    uint64_t corrupt; /* Replicas that failed with CORRUPT. */
} counts;

/* What a member that is down has to damage. */
struct found {
    bool log;
    struct vsr_io_wire_superblock newest; /* revision 0: no valid one. */
    bool segment;                         /* Its start segment's header. */
    uint64_t segment_at;
    uint32_t segment_length;
    bool record; /* The segment's first record. */
    uint64_t record_at;
    uint32_t record_length;
    uint32_t clients;
    char client[DAMAGE_CLIENTS][VSR_IO_CLIENTS_NAME_BYTES];
    uint64_t client_size[DAMAGE_CLIENTS];
    uint32_t images; /* image(): iow_image_fault takes them. */
};

static void file_path(const struct iow_app *app, const char *name, char *path,
                      size_t size)
{
    int written = snprintf(path, size, "%s/%s", app->path, name);

    CHECK(written > 0 && (size_t)written < size);
}

static bool read_at(const struct iow_app *app, const char *name,
                    uint64_t offset, void *bytes, size_t size)
{
    char path[512];
    size_t read = 0;

    file_path(app, name, path, sizeof(path));
    return vsr_sim_file_read(iow.sim, app->node->index, path, offset, bytes,
                             size, &read) == 0 &&
           read == size;
}

/* An image held on media that no iow_image_fault took yet. */
static bool image(const struct iow_snapshot *s)
{
    return s->used && s->synced && s->fault == VSR_IO_OK;
}

/* `clients-<id>`, not a .tmp nor a file set aside. */
static bool clients_name(const char *name)
{
    return strncmp(name, "clients-", 8) == 0 && strchr(name, '.') == NULL &&
           strlen(name) < VSR_IO_CLIENTS_NAME_BYTES;
}

/* The newer valid superblock, its start segment's header and that segment's
 * first record, as the files hold them now. */
static void find_log(const struct iow_app *app, uint64_t size, struct found *f)
{
    static unsigned char block_bytes[4096];
    const uint32_t block = app->options.store.block_bytes;
    struct vsr_io_wire_segment segment;
    struct vsr_io_wire_record record;
    uint64_t slot;

    CHECK(block >= sizeof(f->newest) && block <= sizeof(block_bytes));
    for (uint32_t copy = 0; copy < 2; ++copy) {
        struct vsr_io_wire_superblock superblock;

        if (size >= (copy + 1u) * (uint64_t)block &&
            read_at(app, "log", (uint64_t)copy * block, block_bytes, block) &&
            vsr_io_codec_get_superblock(block_bytes, block, &superblock) ==
                VSR_OK &&
            superblock.revision > f->newest.revision) {
            f->newest = superblock;
        }
    }
    if (f->newest.revision == 0 || f->newest.start_segment == 0 ||
        f->newest.start_slot >= f->newest.slots) {
        return;
    }
    slot = 2 * (uint64_t)block +
           (uint64_t)f->newest.start_slot * f->newest.segment_bytes;
    if (!read_at(app, "log", slot, &segment, sizeof(segment)) ||
        segment.magic != VSR_IO_SEGMENT_MAGIC ||
        segment.segment != f->newest.start_segment) {
        return;
    }
    f->segment = true;
    f->segment_at = slot;
    f->segment_length = segment.length < sizeof(segment) ||
                                segment.length > f->newest.header_blocks * block
                            ? (uint32_t)sizeof(segment)
                            : segment.length;
    f->record_at = slot + (uint64_t)f->newest.header_blocks * block;
    if (read_at(app, "log", f->record_at, &record, sizeof(record)) &&
        record.magic == VSR_IO_RECORD_MAGIC &&
        record.sequence == segment.last_sequence + 1) {
        f->record = true;
        f->record_length =
            record.length < sizeof(record) || record.length > block
                ? (uint32_t)sizeof(record)
                : record.length;
    }
}

static void find(const struct iow_app *app, struct found *f)
{
    uint32_t count = 0;

    memset(f, 0, sizeof(*f));
    if (vsr_sim_dir_count(iow.sim, app->node->index, app->path, &count) != 0) {
        count = 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        char name[VSR_SIM_NAME_BYTES];
        uint64_t size = 0;

        CHECK(vsr_sim_dir_entry(iow.sim, app->node->index, app->path, i, name,
                                sizeof(name), &size) == 0);
        if (strcmp(name, "log") == 0) {
            f->log = true;
            find_log(app, size, f);
        } else if (clients_name(name) && f->clients < DAMAGE_CLIENTS) {
            memcpy(f->client[f->clients], name, strlen(name) + 1);
            f->client_size[f->clients++] = size;
        }
    }
    for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
        f->images += image(&app->snapshots[i]) ? 1 : 0;
    }
}

static void corrupt(const struct iow_app *app, const char *name,
                    uint64_t offset, size_t size)
{
    char path[512];

    file_path(app, name, path, sizeof(path));
    CHECK(vsr_sim_file_corrupt(iow.sim, app->node->index, path, offset, size) ==
          0);
}

/* A clients file with bytes, drawn. */
static uint32_t draw_client(const struct found *f, bool sized)
{
    uint32_t candidates[DAMAGE_CLIENTS];
    uint32_t count = 0;

    for (uint32_t i = 0; i < f->clients; ++i) {
        if (!sized || f->client_size[i] > 0) {
            candidates[count++] = i;
        }
    }
    CHECK(count > 0);
    return candidates[ioc_draw(count)];
}

static bool feasible(const struct damage_member *d, const struct found *f,
                     uint32_t kind)
{
    uint64_t sized = 0;

    for (uint32_t i = 0; i < f->clients; ++i) {
        sized += f->client_size[i] > 0 ? 1 : 0;
    }
    switch (kind) {
    case KIND_SUPERBLOCKS:
        return f->newest.revision != 0;
    case KIND_SEGMENT:
        return f->segment;
    case KIND_RECORD:
        return f->record;
    case KIND_CLIENTS:
        return sized > 0;
    case KIND_IMAGE:
    case KIND_IMAGE_MISSING:
        return f->images > 0;
    case KIND_LOG_MISSING:
        return f->log && d->remove[0] == '\0';
    case KIND_CLIENTS_MISSING:
        return f->clients > 0 && d->remove[0] == '\0';
    default:
        return false;
    }
}

/* Damage on member `index`, which is down. */
static void damage_down(uint32_t index)
{
    struct damage_member *d = &members[index];
    struct iow_app *app = ioc.member[index].app;
    const uint32_t block = app->options.store.block_bytes;
    uint32_t kinds[KINDS];
    uint32_t count = 0;
    uint32_t kind;
    uint32_t pick;
    struct found f;

    CHECK(app->node->crashed);
    find(app, &f);
    for (uint32_t k = 0; k < KIND_BITROT; ++k) {
        if (feasible(d, &f, k)) {
            kinds[count++] = k;
        }
    }
    if (count == 0) {
        ioc_trace("damage member %u: nothing to damage", index + 1);
        return;
    }
    kind = kinds[ioc_draw(count)];
    ioc_mark_damage(index);
    counts.drawn[kind]++;
    switch (kind) {
    case KIND_SUPERBLOCKS:
        /* The first, the second or both. */
        pick = ioc_draw(3);
        for (uint32_t copy = 0; copy < 2; ++copy) {
            if (pick == 2 || pick == copy) {
                corrupt(app, "log",
                        (uint64_t)copy * block + ioc_draw(sizeof(f.newest)), 1);
            }
        }
        ioc_trace("damage member %u: %s (%s)", index + 1, kind_names[kind],
                  pick == 2   ? "both"
                  : pick == 0 ? "first"
                              : "second");
        return;
    case KIND_SEGMENT:
        corrupt(app, "log", f.segment_at + ioc_draw(f.segment_length), 1);
        break;
    case KIND_RECORD:
        corrupt(app, "log", f.record_at + ioc_draw(f.record_length), 1);
        break;
    case KIND_CLIENTS:
        pick = draw_client(&f, true);
        corrupt(app, f.client[pick],
                ioc_draw((uint32_t)(f.client_size[pick] < UINT32_MAX
                                        ? f.client_size[pick]
                                        : UINT32_MAX)),
                1);
        break;
    case KIND_IMAGE:
    case KIND_IMAGE_MISSING:
        for (uint32_t i = 0; i < IOW_SNAPSHOTS; ++i) {
            const struct iow_snapshot *s = &app->snapshots[i];

            if (image(s)) {
                iow_image_fault(app, s->id,
                                kind == KIND_IMAGE ? VSR_IO_CORRUPT
                                                   : VSR_IO_NOT_FOUND);
            }
        }
        break;
    case KIND_LOG_MISSING:
        memcpy(d->remove, "log", sizeof("log"));
        break;
    case KIND_CLIENTS_MISSING:
        pick = draw_client(&f, false);
        memcpy(d->remove, f.client[pick], strlen(f.client[pick]) + 1);
        break;
    default:
        CHECK(false);
    }
    ioc_trace("damage member %u: %s", index + 1, kind_names[kind]);
}

/* ioc.restarting: the file drawn for removal goes before the attach; not
 * while the disk family hangs the node's path records, which the unlink, a
 * record that waits for its answer, would wait on for ever. The member keeps
 * the damage it was marked with, which only relaxes I3 and I4. */
static void damage_restarting(uint32_t index)
{
    struct damage_member *d = &members[index];
    const struct iow_app *app = ioc.member[index].app;
    char path[512];
    uint64_t size;

    if (d->remove[0] == '\0') {
        return;
    }
    file_path(app, d->remove, path, sizeof(path));
    if ((iow.sim->nodes[app->node->index].disk_hung & VSR_SIM_DISK_PATH) != 0) {
        ioc_trace("damage member %u: %s kept, its disk hangs", index + 1,
                  d->remove);
    } else if (vsr_sim_file_size(iow.sim, app->node->index, path, &size) == 0) {
        iow_unlink(app->node, path);
        ioc_trace("damage member %u: %s unlinked", index + 1, d->remove);
    }
    d->remove[0] = '\0';
}

static void rot_begin(uint32_t index)
{
    struct damage_member *d = &members[index];
    struct ioc_member *m = &ioc.member[index];
    const uint32_t ppm = 1000000u >> ioc_draw(DAMAGE_ROT_SHIFTS);
    const uint64_t span =
        (1 + (uint64_t)ioc_draw(DAMAGE_ROT_SPAN)) * ioc.sizes.view_timeout_ns;

    ioc_mark_damage(index);
    counts.drawn[KIND_BITROT]++;
    m->disk.bitrot_ppm = ppm;
    ioc_node_disk(index);
    d->rotting = true;
    d->rot_incarnation = m->app->node->incarnation;
    d->rot_until_ns = iow_now() + span;
    ioc_trace("damage member %u: bit rot %u ppm for %" PRIu64 " ms", index + 1,
              ppm, span / IOW_MS);
}

static void rot_end(uint32_t index)
{
    ioc.member[index].disk.bitrot_ppm = ioc.faults.disk.bitrot_ppm;
    ioc_node_disk(index);
    members[index].rotting = false;
}

static bool down_candidate(uint32_t index)
{
    return ioc.member[index].down && !ioc_gone(index) &&
           ioc_may_lose(index, true);
}

static bool up_candidate(uint32_t index)
{
    return ioc_up(index) && !members[index].rotting &&
           ioc_may_lose(index, true);
}

static void damage_cleared(uint32_t index)
{
    rot_end(index);
    memset(&members[index], 0, sizeof(members[index]));
}

static void damage_configure(void)
{
    memset(members, 0, sizeof(members));
    memset(&counts, 0, sizeof(counts));
    ioc.restarting = damage_restarting;
}

/* Higher while a member that is down may be damaged: base crashes are rare
 * while a member owes, and its restart comes soon. */
static uint32_t damage_weight(void)
{
    uint32_t weight = 0;

    if (ioc.ending) {
        return 0;
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (down_candidate(i)) {
            return 3;
        }
        weight = up_candidate(i) ? 1 : weight;
    }
    return weight;
}

/* A member that is down more often than one that is up: there are fewer. */
static void damage_act(void)
{
    uint32_t down[IOW_NODES];
    uint32_t up[IOW_NODES];
    uint32_t downs = 0;
    uint32_t ups = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (down_candidate(i)) {
            down[downs++] = i;
        } else if (up_candidate(i)) {
            up[ups++] = i;
        }
    }
    CHECK(downs + ups > 0);
    if (downs > 0 && (ups == 0 || ioc_draw(4) != 0)) {
        damage_down(down[ioc_draw(downs)]);
    } else {
        rot_begin(up[ioc_draw(ups)]);
    }
}

/* What the tick sees of member `index`, counted once per incarnation. */
static void damage_count(uint32_t index)
{
    struct damage_member *d = &members[index];
    const struct iow_app *app = ioc.member[index].app;
    const uint32_t incarnation = app->node->incarnation;
    struct vsr_io_store_status store;
    struct vsr_status core;

    if (!ioc_up(index)) {
        return;
    }
    vsr_io_replica_status(app->replica, &core, &store);
    if (core.failure.code != VSR_FAILURE_NONE &&
        core.failure.status == VSR_IO_CORRUPT && d->failed_at != incarnation) {
        d->failed_at = incarnation;
        counts.corrupt++;
        ioc_trace("damage member %u: failed CORRUPT on op type %u", index + 1,
                  core.failure.operation_type);
    }
    if (store.damaged != VSR_IO_STORE_NOT_DAMAGED &&
        core.state == VSR_STATE_NORMAL &&
        core.failure.code == VSR_FAILURE_NONE && d->back_at != incarnation) {
        d->back_at = incarnation;
        counts.back++;
        counts.aside += store.aside_files != 0 ? 1 : 0;
        ioc_trace("damage member %u: NORMAL after damage %u, %u files aside",
                  index + 1, store.damaged, store.aside_files);
    }
}

/* A rot ends after its span, with a crash and a start, the start left to the
 * base while the member's disk fails; or once the member was started again
 * otherwise. */
static void damage_tick(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        struct damage_member *d = &members[i];
        const struct ioc_member *m = &ioc.member[i];

        damage_count(i);
        if (!d->rotting) {
            continue;
        }
        if (m->down || m->app->node->incarnation != d->rot_incarnation) {
            rot_end(i);
            ioc_trace("damage member %u: bit rot ends, member started again",
                      i + 1);
        } else if (iow_now() >= d->rot_until_ns && ioc_may_lose(i, false)) {
            ioc_trace("damage member %u: bit rot ends", i + 1);
            ioc_crash(i);
            rot_end(i);
            if (!ioc_disk_fails(i) && !ioc_gone(i)) {
                ioc_restart(i);
            }
        }
    }
}

/* Every rot ends. A member whose rot was still on, in the incarnation it
 * began in, owes the recovery ioc_mark_damage set until a later start reports
 * it NORMAL: it is crashed, and the end phase starts it again. */
static void damage_stop(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const struct ioc_member *m = &ioc.member[i];

        if (members[i].rotting && !m->down &&
            m->app->node->incarnation == members[i].rot_incarnation &&
            ioc_may_lose(i, false)) {
            ioc_trace("damage member %u: bit rot ends at the end", i + 1);
            ioc_crash(i);
        }
        members[i].rotting = false;
        members[i].remove[0] = '\0';
        ioc.member[i].disk.bitrot_ppm = ioc.faults.disk.bitrot_ppm;
        ioc_node_disk(i);
    }
    ioc_trace("damage: drawn superblocks %" PRIu64 " segment %" PRIu64
              " record %" PRIu64 " clients %" PRIu64 " image %" PRIu64
              " image_missing %" PRIu64 " log_removed %" PRIu64
              " clients_removed %" PRIu64 " bitrot %" PRIu64
              "; back NORMAL %" PRIu64 " (%" PRIu64 " with files aside)"
              "; CORRUPT failures %" PRIu64,
              counts.drawn[KIND_SUPERBLOCKS], counts.drawn[KIND_SEGMENT],
              counts.drawn[KIND_RECORD], counts.drawn[KIND_CLIENTS],
              counts.drawn[KIND_IMAGE], counts.drawn[KIND_IMAGE_MISSING],
              counts.drawn[KIND_LOG_MISSING],
              counts.drawn[KIND_CLIENTS_MISSING], counts.drawn[KIND_BITROT],
              counts.back, counts.aside, counts.corrupt);
}

const struct ioc_family ioc_damage = {.name = "damage",
                                      .flag = IOC_DAMAGE,
                                      .configure = damage_configure,
                                      .weight = damage_weight,
                                      .act = damage_act,
                                      .tick = damage_tick,
                                      .cleared = damage_cleared,
                                      .stop = damage_stop};
