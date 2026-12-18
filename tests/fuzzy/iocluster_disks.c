#include "config.h"

#include "fuzzy/iocluster.h"

#include "io/engine.h"
#include "lib/check.h"
#include "sim/sim.h"
#include "vsr-io.h"
#include "vsr-sim.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/*
 * Flag 16 of the seeded I/O scheduler (docs/design/iocluster.md "Actions"):
 * one member's disk, several or every one fills, fails or hangs, and recovers
 * after a drawn span or at a drawn heal. One fault is in force at a time. A
 * member whose flushes could fail is crashed once the fault has ended and its
 * store acknowledged what it held then, more often than chance, when the
 * budget allows (decisions/failed-flush-writes-again).
 */

enum disk_kind { DISK_FILL, DISK_FAIL, DISK_HANG, DISK_KINDS };

static const char *const kind_names[DISK_KINDS] = {"fills", "fails", "hangs"};

/* The kinds an EIO may hit: those whose failure a store waits out (vsr-io.h
 * "A disk that is full or fails for now"). */
#define DISK_FAILING                                                           \
    (VSR_SIM_DISK_READ | VSR_SIM_DISK_WRITE | VSR_SIM_DISK_FALLOCATE |         \
     VSR_SIM_DISK_FSYNC)
/* Every kind, those that a hang may hold. */
#define DISK_EVERY (DISK_FAILING | VSR_SIM_DISK_PATH)

#define DISK_SPAN_MAX 20u /* View timeouts. */
#define DISK_CRASH_WEIGHT 12u

/* The fault in force. */
static struct {
    bool on;
    uint32_t kind;
    uint32_t victims;                /* Set of member indices. */
    uint32_t incarnation[IOW_NODES]; /* Of each victim's engine at the start,
                                        or of its next one if it is down: a
                                        victim that crashed since leaves. */
    uint64_t until_ns; /* tick ends it once world time is past it; 0: an
                          action heals it. */
    bool flushes;      /* FSYNC among the kinds that fail. */
} fault;

/* A member to crash once its store acknowledged what it held when the fault
 * in which its flushes could fail ended. */
static struct {
    bool due;
    uint32_t incarnation; /* Of its engine then: a crash since drops it. */
    uint64_t mark;        /* Its store's `readable` then. */
} after[IOW_NODES];

static struct vsr_io_store_status store_of(uint32_t index)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(ioc.member[index].app->replica, NULL, &store);
    return store;
}

/* An open fails on an EIO but of a read (store-open.md "Shortages and
 * errors"): a disk fails only under a store that is READY. */
static bool store_ready(uint32_t index)
{
    const struct iow_app *app = ioc.member[index].app;

    return ioc_up(index) && app->replica->store.state == VSR_IO_STORE_READY;
}

/* The bytes the node's disk holds. */
static uint64_t disk_bytes(uint32_t index)
{
    return iow.sim->nodes[index].disk.used_bytes;
}

/* This family's fields of the member's disk faults, back to the world's. */
static void disk_reset(uint32_t index)
{
    struct vsr_sim_disk_faults *disk = &ioc.member[index].disk;

    disk->capacity_bytes = ioc.faults.disk.capacity_bytes;
    disk->error_ppm = ioc.faults.disk.error_ppm;
    disk->error_ops = ioc.faults.disk.error_ops;
    disk->enospc_ppm = ioc.faults.disk.enospc_ppm;
    ioc_node_disk(index);
}

static bool crash_ready(uint32_t index)
{
    struct vsr_io_store_status store;

    if (!after[index].due || !ioc_available(index) ||
        !ioc_may_lose(index, false) ||
        (fault.on && (fault.victims & 1u << index) != 0)) {
        return false;
    }
    store = store_of(index);
    return store.waiting == 0 && store.durable >= after[index].mark;
}

static uint32_t crash_count(void)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        count += crash_ready(i) ? 1u : 0u;
    }
    return count;
}

static void disk_configure(void)
{
    memset(&fault, 0, sizeof(fault));
    memset(after, 0, sizeof(after));
}

/* Begin: weight 3 with no fault in force; heal: 3 with one that an action
 * ends; crash: DISK_CRASH_WEIGHT with a member ready for it. */
static uint32_t disk_weights(uint32_t *weights)
{
    weights[0] = ioc.ending || fault.on ? 0 : 3;
    weights[1] = !ioc.ending && fault.on && fault.until_ns == 0 ? 3 : 0;
    weights[2] = ioc.ending ? 0 : crash_count() > 0 ? DISK_CRASH_WEIGHT : 0;
    return weights[0] + weights[1] + weights[2];
}

static uint32_t disk_weight(void)
{
    uint32_t weights[3];

    return disk_weights(weights);
}

/* One member, several (two to all but one) or every one, of the nodes that
 * hold a replica. */
static uint32_t draw_victims(void)
{
    uint32_t order[IOW_NODES];
    const uint32_t held = ioc_holders(order);
    uint32_t victims = 0;
    uint32_t count;

    switch (ioc_draw(3)) {
    case 0:
        return 1u << order[ioc_draw(held)];
    case 1:
        count = held < 3 ? held : 2 + ioc_draw(held - 2);
        break;
    default:
        for (uint32_t i = 0; i < held; ++i) {
            victims |= 1u << order[i];
        }
        return victims;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t pick = i + ioc_draw(held - i);
        uint32_t chosen = order[pick];

        order[pick] = order[i];
        order[i] = chosen;
        victims |= 1u << chosen;
    }
    return victims;
}

static const char *scope_of(uint32_t victims)
{
    uint32_t holders[IOW_NODES];
    uint32_t count = (uint32_t)__builtin_popcount(victims);

    return count == ioc_holders(holders) ? "every"
           : count == 1                  ? "one"
                                         : "several";
}

static void disk_begin(void)
{
    uint32_t ops = 0;
    uint32_t ppm = 0;
    uint64_t room = 0;
    uint64_t span;

    fault.victims = draw_victims();
    fault.kind = ioc_draw(DISK_KINDS);
    switch (fault.kind) {
    case DISK_FILL:
        /* No free byte, or up to one segment more than it holds. */
        room = ioc_draw(2) == 0
                   ? 0
                   : iow.store.segment_bytes * (1 + ioc_draw(100)) / 100;
        break;
    case DISK_FAIL:
        ops = 1 + ioc_draw(DISK_FAILING);
        ppm = ioc_draw(2) == 0 ? 200000 : 1000000;
        break;
    default:
        ops = 1 + ioc_draw(DISK_EVERY);
        break;
    }
    span = ioc_draw(4) == 0
               ? 0
               : (1 + ioc_draw(DISK_SPAN_MAX)) * ioc.sizes.view_timeout_ns;
    fault.until_ns = span == 0 ? 0 : iow_now() + span;
    fault.flushes = fault.kind == DISK_FAIL && (ops & VSR_SIM_DISK_FSYNC) != 0;
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        struct vsr_sim_disk_faults *disk = &ioc.member[i].disk;

        if (fault.kind == DISK_FAIL && !store_ready(i)) {
            fault.victims &= ~(1u << i);
        }
        if ((fault.victims & 1u << i) == 0) {
            continue;
        }
        fault.incarnation[i] = ioc.member[i].app->node->incarnation +
                               (ioc.member[i].down ? 1u : 0u);
        if (fault.kind == DISK_HANG) {
            vsr_sim_disk_hang_ops(iow.sim, i, ops);
            continue;
        }
        if (fault.kind == DISK_FILL) {
            disk->capacity_bytes = disk_bytes(i) + room;
        } else {
            disk->error_ops = ops;
            disk->error_ppm = ppm;
        }
        ioc_node_disk(i);
    }
    fault.on = fault.victims != 0;
    if (!fault.on) {
        ioc_trace("disk %s on no member: no store READY",
                  kind_names[fault.kind]);
        return;
    }
    ioc_trace("disk %s on %s member set 0x%x: ops 0x%x ppm %u room %" PRIu64
              ", %s %" PRIu64 " ms",
              kind_names[fault.kind], scope_of(fault.victims), fault.victims,
              ops, ppm, room, span == 0 ? "until a heal" : "for",
              span / IOW_MS);
}

/* A victim that crashed since the fault began leaves it, before it can be
 * started again: its crash ended a hang, and an open must not meet a disk
 * that fails. */
static void disk_leave(void)
{
    for (uint32_t i = 0; fault.on && i < ioc.nodes; ++i) {
        const uint32_t incarnation = ioc.member[i].app->node->incarnation;

        if ((fault.victims & 1u << i) == 0 ||
            incarnation < fault.incarnation[i] ||
            (incarnation == fault.incarnation[i] && !ioc.member[i].down)) {
            continue;
        }
        if (fault.kind == DISK_HANG) {
            vsr_sim_disk_hang_ops(iow.sim, i, 0);
        } else {
            disk_reset(i);
        }
        fault.victims &= ~(1u << i);
        fault.on = fault.victims != 0;
        ioc_trace("disk %s: member %u leaves it at its crash",
                  kind_names[fault.kind], i + 1);
    }
}

static void disk_end(const char *how)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if ((fault.victims & 1u << i) == 0) {
            continue;
        }
        if (fault.kind == DISK_HANG) {
            vsr_sim_disk_hang_ops(iow.sim, i, 0);
        } else {
            disk_reset(i);
        }
        if (fault.flushes && ioc_up(i)) {
            after[i].due = true;
            after[i].incarnation = ioc.member[i].app->node->incarnation;
            after[i].mark = store_of(i).readable;
        }
    }
    ioc_trace("disk %s ends (%s) on member set 0x%x", kind_names[fault.kind],
              how, fault.victims);
    fault.on = false;
}

static void disk_crash(void)
{
    uint32_t pick = ioc_draw(crash_count());

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (!crash_ready(i)) {
            continue;
        }
        if (pick-- == 0) {
            ioc_trace("disk crash of member %u after flushes failed", i + 1);
            after[i].due = false;
            ioc_crash(i);
            return;
        }
    }
    CHECK(false);
}

static void disk_act(void)
{
    uint32_t weights[3];
    uint32_t pick = ioc_draw(disk_weights(weights));

    CHECK(!ioc.ending);
    if (pick < weights[0]) {
        disk_begin();
    } else if (pick - weights[0] < weights[1]) {
        disk_end("healed");
    } else {
        disk_crash();
    }
}

static void disk_tick(void)
{
    if (ioc.ending) {
        return;
    }
    disk_leave();
    if (fault.on && fault.until_ns != 0 && iow_now() >= fault.until_ns) {
        disk_end("span");
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (after[i].due &&
            (!ioc_up(i) ||
             ioc.member[i].app->node->incarnation != after[i].incarnation)) {
            after[i].due = false;
        }
    }
}

static void disk_cleared(uint32_t index)
{
    disk_reset(index);
    vsr_sim_disk_hang_ops(iow.sim, index, 0);
    fault.victims &= ~(1u << index);
    fault.on = fault.on && fault.victims != 0;
    after[index].due = false;
}

static void disk_stop(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        disk_reset(i);
        vsr_sim_disk_hang_ops(iow.sim, i, 0);
    }
    memset(&fault, 0, sizeof(fault));
    memset(after, 0, sizeof(after));
}

const struct ioc_family ioc_disks = {.name = "disks",
                                     .flag = IOC_DISKS,
                                     .configure = disk_configure,
                                     .weight = disk_weight,
                                     .act = disk_act,
                                     .tick = disk_tick,
                                     .cleared = disk_cleared,
                                     .stop = disk_stop};
