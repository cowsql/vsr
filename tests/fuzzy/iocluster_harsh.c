#include "config.h"

#include "fuzzy/iocluster.h"

#include "lib/check.h"
#include "vsr-io.h"
#include "vsr-sim.h"
#include "vsr.h"

/*
 * Flag 8 of the seeded I/O scheduler, harsh crashes (docs/design/iocluster.md
 * "Actions"): a crash loses unsynced blocks and names, and takes a member in
 * any state, recovering or installing included, several members within the
 * budget, and under VSR_DURABLE the whole group, started again together. One
 * crash in four is aimed at a member whose store became READY with a log made
 * since its last start and that has published no checkpoint since: until
 * then only the log's own creation flushed the directory that holds its name
 * (decisions/log-created-aside).
 */

/* Of the crashes this family draws, one in IOC_HARSH_AIM is aimed at the
 * window after a log was made, one in IOC_HARSH_OUTAGE takes the whole group
 * under VSR_DURABLE. */
#define IOC_HARSH_AIM 4u
#define IOC_HARSH_OUTAGE 8u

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

    if (!ioc_up(index) ||
        app->replica->store.state != VSR_IO_STORE_READY) {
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
    for (uint32_t i = 0; i < ioc.members; ++i) {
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

/* Under VSR_DURABLE, every member may go down at once when no more than f of
 * them would owe a recovery afterwards: those that owe one already and those
 * whose store was never READY. */
static bool outage_allowed(void)
{
    uint32_t owing = 0;
    uint32_t up = 0;

    if (ioc.durability != VSR_DURABLE) {
        return false;
    }
    for (uint32_t i = 0; i < ioc.members; ++i) {
        const struct ioc_member *m = &ioc.member[i];
        bool ready = m->ready_once ||
                     (ioc_up(i) && m->app->replica->store.state ==
                                       VSR_IO_STORE_READY);

        up += ioc_up(i) ? 1u : 0u;
        owing += m->owes || (ioc_up(i) && !ready) ? 1u : 0u;
    }
    return up > 0 && owing <= ioc.f;
}

static uint32_t down_count(void)
{
    uint32_t down = 0;

    for (uint32_t i = 0; i < ioc.members; ++i) {
        down += ioc.member[i].down ? 1u : 0u;
    }
    return down;
}

static void crash_one(uint32_t index, bool aimed)
{
    const struct vsr_status core = core_of(index);

    ioc_trace("harsh: crash member %u in state %s%s, %u down before",
              index + 1, state_name(core.state),
              aimed ? ", aimed: log made, no checkpoint" : "", down_count());
    ioc_crash(index);
}

/* Every member that is up crashes, then every member starts again. */
static void outage(void)
{
    ioc_trace("harsh: whole group down");
    for (uint32_t i = 0; i < ioc.members; ++i) {
        if (ioc_up(i)) {
            CHECK(ioc_may_lose(i, false));
            crash_one(i, in_window(i));
        }
    }
    for (uint32_t i = 0; i < ioc.members; ++i) {
        ioc_restart(i);
    }
    ioc_trace("harsh: whole group started again");
}

static uint32_t harsh_weight(void)
{
    uint32_t crashable[IOW_NODES];
    uint32_t aimed[IOW_NODES];
    uint32_t aimed_count;

    return candidates(crashable, aimed, &aimed_count) > 0 ? 2 : 0;
}

static void harsh_act(void)
{
    uint32_t crashable[IOW_NODES];
    uint32_t aimed[IOW_NODES];
    uint32_t aimed_count;
    uint32_t count = candidates(crashable, aimed, &aimed_count);

    CHECK(count > 0);
    if (aimed_count > 0 && ioc_draw(IOC_HARSH_AIM) == 0) {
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

const struct ioc_family ioc_harsh = {"harsh",   IOC_HARSH, harsh_configure,
                                     harsh_weight, harsh_act, NULL,
                                     NULL};
