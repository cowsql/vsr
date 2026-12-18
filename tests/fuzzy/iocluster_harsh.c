#include "config.h"

#include "fuzzy/iocluster.h"

#include "io/engine.h"
#include "lib/check.h"
#include "vsr-io.h"
#include "vsr-sim.h"
#include "vsr.h"

/*
 * Flag 8 of the seeded I/O scheduler, harsh crashes (docs/design/iocluster.md
 * "Actions"): a crash loses unsynced blocks and names, and takes a member in
 * any state, recovering or installing included, several members within the
 * budget, and under VSR_DURABLE the whole group, started again together; a
 * member that is down may be started again only to crash once more. One
 * crash in four is aimed at a member whose store became READY with a log made
 * since its last start and that has published no checkpoint since: until
 * then only the log's own creation flushed the directory that holds its name
 * (decisions/log-created-aside).
 */

/* Of the crashes of members that are up, one in IOC_HARSH_AIM is aimed at
 * the window after a log was made, when a member is in it; of the others, one
 * in IOC_HARSH_OUTAGE takes the whole group under VSR_DURABLE. */
#define IOC_HARSH_AIM 4u
#define IOC_HARSH_OUTAGE 8u
#define IOC_HARSH_US UINT64_C(1000)
/* A member started again crashes after at most 2^IOC_HARSH_SPAN_BITS us
 * (a start takes about a millisecond), or once it is where it was aimed at:
 * the world runs in slices of IOC_HARSH_SLICE, and a span is rounded up to
 * a whole number of them. */
#define IOC_HARSH_SPAN_BITS 11u
#define IOC_HARSH_SLICE (20 * IOC_HARSH_US)

/* What crash_starting waits for before it crashes the member again. */
enum harsh_at {
    HARSH_AT_SPAN,
    HARSH_AT_RECOVERING,
    HARSH_AT_FETCHING,
    HARSH_AT_COUNT
};

static const char *state_name(uint32_t state)
{
    switch (state) {
    case VSR_STATE_STARTING:
        return "starting";
    case VSR_STATE_WARMING:
        return "warming";
    case VSR_STATE_RECOVERING:
        return "recovering";
    case VSR_STATE_NORMAL:
        return "normal";
    case VSR_STATE_VIEW_CHANGE:
        return "view-change";
    case VSR_STATE_TRANSITIONING:
        return "transitioning";
    case VSR_STATE_FAILED:
        return "failed";
    default:
        return "other";
    }
}

static struct vsr_status core_of(uint32_t index)
{
    struct vsr_status core;

    vsr_io_replica_status(ioc.member[index].app->replica, &core, NULL);
    return core;
}

/* Its store is READY on a log made since its last start, a NEW one or one
 * that a recovery found missing (empty, with no checkpoint), and the core has
 * published no checkpoint since, whose clients file would have flushed the
 * directory again. */
static bool in_window(uint32_t index)
{
    const struct iow_app *app = ioc.member[index].app;
    bool made;

    if (!ioc_up(index) || app->replica->store.state != VSR_IO_STORE_READY) {
        return false;
    }
    made = app->options.core.start_mode == VSR_START_NEW ||
           (app->recovered && app->recovered_sequence == 0 &&
            app->recovered_checkpoint_op == 0);
    return made && core_of(index).checkpoint_op == 0;
}

/* The members this family may crash now: up, in any state, and within the
 * budget; in *aimed, those of them in the window. */
static uint32_t candidates(uint32_t *crashable, uint32_t *aimed,
                           uint32_t *aimed_count)
{
    uint32_t count = 0;

    *aimed_count = 0;
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (!ioc_up(i) || !ioc_may_lose(i, false)) {
            continue;
        }
        crashable[count++] = i;
        if (in_window(i)) {
            aimed[(*aimed_count)++] = i;
        }
    }
    return count;
}

/* Whether the disk family (flag 16) holds the member's disk full or failing:
 * a crash ends a hang, but not these, which a crashed member leaves only at
 * that family's next tick, before it can be started again. */
static bool disk_faulted(uint32_t index)
{
    const struct vsr_sim_disk_faults *disk = &ioc.member[index].disk;
    const struct vsr_sim_disk_faults *world = &ioc.faults.disk;

    return disk->capacity_bytes != world->capacity_bytes ||
           disk->error_ppm != world->error_ppm ||
           disk->error_ops != world->error_ops ||
           disk->enospc_ppm != world->enospc_ppm;
}

/* Under VSR_DURABLE, every member may go down at once when no more than f of
 * them would owe a recovery afterwards: those that owe one already and those
 * whose store was never READY; and when no disk is full or failing, since
 * every member starts again in the same action. */
static bool outage_allowed(void)
{
    uint32_t owing = 0;
    uint32_t up = 0;

    if (ioc.durability != VSR_DURABLE) {
        return false;
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const struct ioc_member *m = &ioc.member[i];
        bool ready =
            m->ready_once ||
            (ioc_up(i) && m->app->replica->store.state == VSR_IO_STORE_READY);

        if (m->replica == VSR_NO_REPLICA) {
            continue;
        }
        if (disk_faulted(i)) {
            return false;
        }
        up += ioc_up(i) ? 1u : 0u;
        owing += m->owes || (ioc_up(i) && !ready) ? 1u : 0u;
    }
    return up > 0 && owing <= ioc.f;
}

static uint32_t down_count(void)
{
    uint32_t down = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        down += ioc.member[i].down ? 1u : 0u;
    }
    return down;
}

static void crash_one(uint32_t index, bool aimed)
{
    const struct vsr_status core = core_of(index);

    ioc_trace("harsh: crash member %u in state %s%s%s, %u down before",
              index + 1, state_name(core.state),
              ioc.member[index].app->fetch.active ? ", fetching" : "",
              aimed ? ", aimed: log made, no checkpoint" : "", down_count());
    ioc_crash(index);
}

/* Whether member `index` has reached what crash_starting aims at. */
static bool reached(uint32_t index, uint32_t target)
{
    if (!ioc_up(index)) {
        return true;
    }
    switch (target) {
    case HARSH_AT_RECOVERING:
        return core_of(index).state == VSR_STATE_RECOVERING ||
               ioc.member[index].app->fetch.active;
    case HARSH_AT_FETCHING:
        return ioc.member[index].app->fetch.active;
    default:
        return false;
    }
}

/* A member that is down starts again and crashes again, if the budget
 * allows, after a drawn span, or as soon as it recovers from its peers or
 * fetches a checkpoint within a view timeout: a crash while it starts,
 * recovers, fetches or installs. */
static void crash_starting(const uint32_t *down, uint32_t count)
{
    const uint32_t index = down[ioc_draw(count)];
    const uint32_t target = ioc_draw(HARSH_AT_COUNT);
    uint64_t span = ioc.sizes.view_timeout_ns;

    if (target == HARSH_AT_SPAN) {
        /* As likely within each power of two. */
        const uint32_t bits = ioc_draw(IOC_HARSH_SPAN_BITS + 1);

        span = (1 + ioc_draw(1u << bits)) * IOC_HARSH_US;
    }
    ioc_restart(index);
    for (uint64_t ran = 0; ran < span && !reached(index, target);
         ran += IOC_HARSH_SLICE) {
        iow_run_for(IOC_HARSH_SLICE);
    }
    if (ioc_up(index) && ioc_may_lose(index, false)) {
        crash_one(index, false);
    } else {
        ioc_trace("harsh: member %u stays up", index + 1);
    }
}

/* Every member that is up crashes, then every member starts again. */
static void outage(void)
{
    ioc_trace("harsh: whole group down");
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc_up(i)) {
            CHECK(ioc_may_lose(i, false));
            crash_one(i, in_window(i));
        }
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc.member[i].down) {
            ioc_restart(i);
        }
    }
    ioc_trace("harsh: whole group started again");
}

/* Members that are down: harsh may start one again to crash it soon. */
static uint32_t down_members(uint32_t *down)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc.member[i].down) {
            down[count++] = i;
        }
    }
    return count;
}

static uint32_t harsh_weight(void)
{
    uint32_t crashable[IOW_NODES];
    uint32_t aimed[IOW_NODES];
    uint32_t down[IOW_NODES];
    uint32_t aimed_count;

    return (candidates(crashable, aimed, &aimed_count) > 0 ? 2u : 0u) +
           (down_members(down) > 0 ? 1u : 0u);
}

static void harsh_act(void)
{
    uint32_t crashable[IOW_NODES];
    uint32_t aimed[IOW_NODES];
    uint32_t down[IOW_NODES];
    uint32_t aimed_count;
    const uint32_t count = candidates(crashable, aimed, &aimed_count);
    const uint32_t downs = down_members(down);
    const uint32_t crash_weight = count > 0 ? 2u : 0u;

    CHECK(crash_weight + (downs > 0 ? 1u : 0u) > 0);
    if (ioc_draw(crash_weight + (downs > 0 ? 1u : 0u)) >= crash_weight) {
        crash_starting(down, downs);
    } else if (aimed_count > 0 && ioc_draw(IOC_HARSH_AIM) == 0) {
        crash_one(aimed[ioc_draw(aimed_count)], true);
    } else if (ioc.durability == VSR_DURABLE &&
               ioc_draw(IOC_HARSH_OUTAGE) == 0 && outage_allowed()) {
        outage();
    } else {
        crash_one(crashable[ioc_draw(count)], false);
    }
}

/* Before the world opens: a crash keeps each unsynced block and name with
 * this chance. */
static void harsh_configure(void)
{
    ioc.faults.disk.unsynced_keep_ppm = ioc_draw(1000000);
    ioc_header("  harsh: unsynced_keep_ppm %u",
               ioc.faults.disk.unsynced_keep_ppm);
}

const struct ioc_family ioc_harsh = {.name = "harsh",
                                     .flag = IOC_HARSH,
                                     .configure = harsh_configure,
                                     .weight = harsh_weight,
                                     .act = harsh_act};
