#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* Regression for `tests/fuzzy/cluster 2030 1 600 quiet 127`.
 *
 * A primary of five members had a log load outstanding for the peer at index
 * 4 when it entered an epoch of four members. The completion moved the send
 * cursor back to index 4, which the new group does not have. The cursor wraps
 * only at the group's last index, so it walked on past the members and then
 * past the peer array: the primary sent to replica 0 and overwrote its own
 * state with the bookkeeping of those sends.
 *
 * Scenario: replica 5 alone misses entries that leave the primary's cache, so
 * the load of entry 1 is for the peer at index 4. The host holds that load
 * while the group becomes {1, 2, 3} with the same primary, then completes it.
 * The primary must send PREPARE and COMMIT to its two peers only, and the new
 * group must reach STEADY and commit. */

enum { NODES = 5, NEXT = 3, PRIMARY = 1, LAGGING = 5, COMMANDS = 8 };

struct group {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    bool hold_load; /* The primary's log loads stay outstanding. */
};

static struct vsr_status status(const struct group *g, uint64_t replica)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(g->nodes[replica - 1]), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool log_load(const struct vsr_op *op)
{
    return op->type == VSR_OP_LOAD &&
           ((const struct vsr_store_read *)op->data)->type == VSR_LOAD_LOG;
}

/* The first entry of the primary's outstanding log load; zero without one. */
static uint64_t loading(const struct group *g)
{
    const struct mem_node *primary = g->nodes[PRIMARY - 1];
    for (size_t i = 0; i < mem_node_effects(primary); i++) {
        const struct vsr_op *op = mem_node_effect(primary, i);
        if (log_load(op))
            return ((const struct vsr_store_read *)op->data)->first;
    }
    return 0;
}

/* In the new epoch the primary prepares and commits with its peers alone. */
static void check_sends(const struct group *g)
{
    const struct mem_node *primary = g->nodes[PRIMARY - 1];
    for (size_t i = 0; i < mem_node_effects(primary); i++) {
        const struct vsr_op *op = mem_node_effect(primary, i);
        if (op->type != VSR_OP_SEND)
            continue;
        const struct vsr_message *message = op->data;
        if (message->epoch == 1 && (message->type == VSR_MSG_PREPARE ||
                                    message->type == VSR_MSG_COMMIT))
            CHECK(op->arg > PRIMARY && op->arg <= NEXT);
    }
}

static bool turn(struct group *g)
{
    bool progress = false;
    for (size_t i = 0; i < NODES; i++) {
        struct mem_node *node = g->nodes[i];
        const struct mem_step step = mem_node_event(node, NULL);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        progress |= step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
        check_sends(g);
        for (size_t j = 0; j < mem_node_effects(node); j++) {
            if (g->hold_load && i == PRIMARY - 1 &&
                log_load(mem_node_effect(node, j)))
                continue;
            if (mem_node_complete(node, j, VSR_IO_OK)) {
                progress = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < mem_cluster_messages(g->cluster); i++) {
        uint64_t to;
        (void)mem_cluster_message(g->cluster, i, &to);
        if (to == LAGGING) {
            mem_cluster_drop(g->cluster, i);
            progress = true;
            break;
        }
        if (mem_cluster_deliver(g->cluster, i)) {
            progress = true;
            break;
        }
    }
    mem_cluster_check(g->cluster);
    return progress;
}

static void settle(struct group *g)
{
    for (unsigned i = 0; i < 100000; i++)
        if (!turn(g))
            return;
    CHECK(false);
}

static void tick(struct group *g)
{
    g->now += 10;
    for (size_t i = 0; i < NODES; i++)
        CHECK(mem_node_time(g->nodes[i], g->now).consumed == 1);
    settle(g);
}

static void submit(struct group *g, uint64_t number, uint64_t epoch,
                   uint32_t type, const void *body)
{
    const struct vsr_request request = {{{7, number}, 1}, epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, number, &request, 1};
    CHECK(mem_node_event(g->nodes[PRIMARY - 1], &event).consumed == 1);
    settle(g);
}

static void command(struct group *g, uint64_t number, uint64_t epoch)
{
    const struct vsr_span span = {"load", 4};
    const struct vsr_blob body = {&span, 4, 1, 0};
    submit(g, number, epoch, VSR_REQUEST_COMMAND, &body);
}

static bool all_applied(const struct group *g, uint64_t op)
{
    for (uint64_t replica = 1; replica <= NEXT; replica++)
        if (status(g, replica).applied < op)
            return false;
    return true;
}

static bool all_steady(const struct group *g)
{
    for (uint64_t replica = 1; replica <= NEXT; replica++) {
        const struct vsr_status s = status(g, replica);
        if (s.state != VSR_STATE_NORMAL || s.epoch != 1 ||
            s.configuration->phase != VSR_EPOCH_STEADY)
            return false;
    }
    return true;
}

int main(void)
{
    static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                     {2, VSR_MEMBER_FULL, 0},
                                                     {3, VSR_MEMBER_FULL, 0},
                                                     {4, VSR_MEMBER_FULL, 0},
                                                     {5, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership five = {0, members, NODES, 2};
    const struct vsr_membership three = {1, members, NEXT, 1};
    struct group g = {mem_cluster_create(), {0}, 0, false};
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options(i + 1, &five);
        options.limits.log_cache_entries = 4;
        options.limits.batch_entries = 1;
        /* Replica 5 hears nobody; no election may move the primary. */
        options.view_timeout_ns = 1000000;
        g.nodes[i] = mem_cluster_add(g.cluster, &options);
        CHECK(mem_node_time(g.nodes[i], 0).consumed == 1);
    }
    settle(&g);
    CHECK(status(&g, PRIMARY).primary == PRIMARY);

    /* Only replica 5 misses entry 1, which the primary no longer caches. */
    for (uint64_t i = 1; i <= COMMANDS; i++)
        command(&g, i, 0);
    for (unsigned i = 0; i < 100 && !all_applied(&g, COMMANDS); i++)
        tick(&g);
    CHECK(all_applied(&g, COMMANDS));
    CHECK(status(&g, 4).applied == COMMANDS);
    CHECK(status(&g, LAGGING).committed == 0);

    /* The retry deadline resends from there: the load is for index 4. */
    g.hold_load = true;
    for (unsigned i = 0; i < 100 && loading(&g) == 0; i++)
        tick(&g);
    CHECK(loading(&g) == 1);

    submit(&g, COMMANDS + 1, 0, VSR_REQUEST_RECONFIGURE, &three);
    for (unsigned i = 0; i < 100 && status(&g, PRIMARY).epoch == 0; i++)
        tick(&g);
    CHECK(status(&g, PRIMARY).epoch == 1);
    CHECK(loading(&g) == 1);

    g.hold_load = false;
    for (unsigned i = 0; i < 100 && !all_steady(&g); i++)
        tick(&g);
    CHECK(all_steady(&g));
    CHECK(status(&g, PRIMARY).primary == PRIMARY);
    command(&g, COMMANDS + 2, 1);
    for (unsigned i = 0; i < 100 && !all_applied(&g, COMMANDS + 2); i++)
        tick(&g);
    CHECK(all_applied(&g, COMMANDS + 2));
    mem_cluster_destroy(g.cluster);
    return 0;
}
