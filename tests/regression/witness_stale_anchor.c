#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* Regression for a witness that kept a remote anchor its own anchor had
 * passed. It was found by reading src/checkpoint.c against its design; no
 * seed is recorded for it.
 *
 * A witness retains one advertised checkpoint until it can publish it, and
 * replaces it only with a smaller one. When checkpoint_op moved to or past
 * the retained checkpoint by another way, nothing released it: it could no
 * longer be published, and every later advertisement was larger, so none
 * replaced it. Until the epoch changed the witness published no newer anchor
 * and its log grew behind the last one.
 *
 * Three schedules leave the witness with such an anchor. In two, a transfer
 * holds publication and then restores the retained checkpoint, or one beyond
 * it. In the third, the members advertise a checkpoint again while the STORE
 * that publishes it is outstanding. Each time, the next checkpoint f + 1 full
 * members advertise must become the witness's anchor, and the witness must
 * trim behind it in the same epoch. */

enum { NODES = 3, PRIMARY = 0, BACKUP = 1, WITNESS = 2 };

enum stale {
    RESTORE_SAME,  /* A transfer restores the retained checkpoint. */
    RESTORE_ABOVE, /* A transfer restores a checkpoint beyond it. */
    PUBLISH_SAME   /* It is advertised again while it is published. */
};

struct schedule {
    bool isolate_witness; /* Drop all traffic to and from the witness. */
    bool hide_coverage;   /* Drop CHECKPOINT advertisements to the witness. */
    bool hold_anchor;     /* Leave the witness's anchor STORE pending. */
    size_t advertised;    /* CHECKPOINT messages the witness received. */
};

struct group {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    struct schedule schedule;
    uint64_t now;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static uint64_t readable_begin(struct mem_node *node)
{
    const struct vsr_recovered *recovered = mem_store_recovered(
        mem_node_store(node), mem_store_readable(mem_node_store(node)));
    return recovered == NULL ? 1 : recovered->log_begin;
}

/* The STORE that publishes or restores a checkpoint. */
static bool stores_anchor(const struct vsr_op *operation, uint32_t type)
{
    if (operation->type != VSR_OP_STORE)
        return false;
    const struct vsr_store *batch = operation->data;
    for (uint32_t i = 0; i < batch->count; i++)
        if (batch->changes[i].type == type)
            return true;
    return false;
}

static bool anchor_pending(struct mem_node *node, uint32_t type)
{
    for (size_t i = 0; i < mem_node_effects(node); i++)
        if (stores_anchor(mem_node_effect(node, i), type))
            return true;
    return false;
}

static bool held(const struct schedule *schedule, size_t node,
                 const struct vsr_op *operation)
{
    return schedule->hold_anchor && node == WITNESS &&
           (stores_anchor(operation, VSR_STORE_PUBLISH_CHECKPOINT) ||
            stores_anchor(operation, VSR_STORE_RESTORE_CHECKPOINT));
}

static bool route(struct group *g, size_t index)
{
    uint64_t to;
    const struct vsr_message *message =
        mem_cluster_message(g->cluster, index, &to);
    const bool advertisement =
        to == WITNESS + 1 && message->type == VSR_MSG_CHECKPOINT;
    if ((g->schedule.hide_coverage && advertisement) ||
        (g->schedule.isolate_witness &&
         (to == WITNESS + 1 || message->from == WITNESS + 1))) {
        mem_cluster_drop(g->cluster, index);
        return true;
    }
    if (!mem_cluster_deliver(g->cluster, index))
        return false;
    if (advertisement)
        g->schedule.advertised++;
    return true;
}

static void drive(struct group *g)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (size_t i = 0; i < NODES; i++) {
            const struct mem_step step = mem_node_event(g->nodes[i], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g->nodes[i]); j++) {
                if (held(&g->schedule, i, mem_node_effect(g->nodes[i], j)))
                    continue;
                if (mem_node_complete(g->nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(g->cluster); i++) {
            if (route(g, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(g->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void beat(struct group *g)
{
    g->now += 10;
    for (size_t i = 0; i < NODES; i++)
        CHECK(mem_node_time(g->nodes[i], g->now).consumed == 1);
    drive(g);
}

static void commit(struct group *g, uint64_t first, uint64_t last)
{
    for (uint64_t op = first; op <= last; op++) {
        const struct vsr_span span = {"stale anchor", 12};
        const struct vsr_blob command = {&span, 12, 1, 0};
        const struct vsr_request request = {
            {{100, op}, 1}, 0, VSR_REQUEST_COMMAND, 0, &command};
        const struct vsr_event event = {VSR_EVENT_REQUEST, 0, op, &request, 1};
        CHECK(mem_node_event(g->nodes[PRIMARY], &event).consumed == 1);
        drive(g);
        CHECK(status(g->nodes[PRIMARY]).applied == op);
    }
}

static void checkpoint(struct group *g, size_t node, uint64_t op)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(g->nodes[node], &event).consumed == 1);
    drive(g);
    CHECK(status(g->nodes[node]).checkpoint_op == op);
    CHECK(readable_begin(g->nodes[node]) == op + 1);
}

static void build(struct group *g)
{
    const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                              {2, VSR_MEMBER_FULL, 0},
                                              {3, VSR_MEMBER_WITNESS, 0}};
    const struct vsr_membership membership = {0, members, NODES, 1};
    *g = (struct group){.cluster = mem_cluster_create()};
    for (uint32_t i = 0; i < NODES; i++) {
        const struct vsr_options options =
            mem_options((uint64_t)i + 1, &membership);
        g->nodes[i] = mem_cluster_add(g->cluster, &options);
        CHECK(mem_node_time(g->nodes[i], 0).consumed == 1);
    }
    drive(g);
}

/* Bring the witness to the STORE that moves its anchor to op 4, and leave
 * that STORE pending. */
static void hold_restore(struct group *g, enum stale stale)
{
    struct mem_node *witness = g->nodes[WITNESS];
    commit(g, 1, 2);
    if (stale == RESTORE_ABOVE) {
        /* One promise of op 2 is not enough to publish it. */
        checkpoint(g, PRIMARY, 2);
        CHECK(g->schedule.advertised == 1);
    }
    /* The witness misses entries the full members then trim, so it can only
     * follow them through a transfer that restores their checkpoint. */
    g->schedule.isolate_witness = true;
    commit(g, 3, 4);
    checkpoint(g, PRIMARY, 4);
    checkpoint(g, BACKUP, 4);
    g->schedule.isolate_witness = false;
    g->schedule.hide_coverage = true;
    g->schedule.hold_anchor = true;
    for (unsigned round = 0;
         !anchor_pending(witness, VSR_STORE_RESTORE_CHECKPOINT); round++) {
        CHECK(round < 4);
        beat(g);
    }
    g->schedule.hide_coverage = false;
}

static void hold_publish(struct group *g)
{
    commit(g, 1, 4);
    beat(g);
    CHECK(status(g->nodes[WITNESS]).committed == 4);
    g->schedule.hold_anchor = true;
    checkpoint(g, PRIMARY, 4);
    checkpoint(g, BACKUP, 4);
    CHECK(anchor_pending(g->nodes[WITNESS], VSR_STORE_PUBLISH_CHECKPOINT));
}

static void newer_anchor_replaces(enum stale stale)
{
    struct group g;
    build(&g);
    struct mem_node *witness = g.nodes[WITNESS];
    if (stale == PUBLISH_SAME)
        hold_publish(&g);
    else
        hold_restore(&g, stale);
    CHECK(status(witness).checkpoint_op == 0);

    /* Both full members advertise op 4 while the STORE is pending. */
    g.schedule.advertised = 0;
    beat(&g);
    CHECK(g.schedule.advertised >= 2);
    CHECK(status(witness).checkpoint_op == 0);
    g.schedule.hold_anchor = false;
    drive(&g);
    CHECK(status(witness).state == VSR_STATE_NORMAL);
    CHECK(status(witness).role == VSR_MEMBER_WITNESS);
    CHECK(status(witness).checkpoint_op == 4);
    CHECK(readable_begin(witness) == 5);

    commit(&g, 5, 6);
    checkpoint(&g, PRIMARY, 6);
    checkpoint(&g, BACKUP, 6);
    beat(&g);
    beat(&g);
    CHECK(status(witness).committed == 6);
    CHECK(status(witness).checkpoint_op == 6);
    CHECK(readable_begin(witness) == 7);
    CHECK(status(witness).epoch == 0);
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    newer_anchor_replaces(RESTORE_SAME);
    newer_anchor_replaces(RESTORE_ABOVE);
    newer_anchor_replaces(PUBLISH_SAME);
    return 0;
}
