#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* A replica in a handoff that can make no offer drops a discovery.
 *
 * Origin: `tests/fuzzy/cluster 1 1 600 quiet 160`. A replica that enters an
 * epoch whose boundary it lacks has no offer to give until that boundary is in
 * its own log. It refused the discovery of another such replica with VSR_AGAIN
 * instead of consuming it. No completion and no deadline of its own lifted the
 * refusal, only a later message: the answer to its own discovery. A host that
 * hands over the messages of a replica in order, as the I/O engine does, never
 * got to that answer. Now the discovery is consumed and dropped
 * (decisions/messages-dropped-not-refused), and the asking replica's timer
 * moves it on.
 *
 * Two of five members miss the RECONFIGURE that keeps the same members, and
 * learn the new epoch from its announcement. The network loses the answer to
 * the first discovery of one, and the discoveries of the other until it asks
 * the first. From then on nothing is lost, every member is available, and each
 * gets its messages in the order they were sent. */

enum { NODES = 5, PRIMARY = 0, ASKED = 3, ASKING = 4 };

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

/* Whether the network loses a message while the epoch is being announced. */
static bool lost(const struct vsr_message *message, uint64_t to)
{
    if (to < ASKED + 1)
        return message->from == ASKING + 1 &&
               message->type == VSR_MSG_GET_STATE;
    return message->epoch == 0 ||
           (to == ASKED + 1 && message->type == VSR_MSG_NEW_STATE);
}

/* Runs the group until nothing moves. Only the oldest message to each replica
 * is offered to it. With faults, it stops once the asked member holds the
 * discovery of the asking one at the head of its queue. */
static bool drive(struct mem_cluster *cluster, struct mem_node **nodes,
                  bool faults)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool offered[NODES] = {false};
        bool progress = false;
        for (size_t i = 0; i < NODES; i++) {
            const struct mem_step step = mem_node_event(nodes[i], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(nodes[i]); j++) {
                if (mem_node_complete(nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
            uint64_t to;
            const struct vsr_message *message =
                mem_cluster_message(cluster, i, &to);
            if (faults && lost(message, to)) {
                mem_cluster_drop(cluster, i);
                progress = true;
                break;
            }
            if (offered[to - 1])
                continue;
            offered[to - 1] = true;
            if (faults && to == ASKED + 1 && message->from == ASKING + 1 &&
                message->type == VSR_MSG_GET_STATE)
                return true;
            if (mem_cluster_deliver(cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(cluster);
        if (!progress)
            return false;
    }
    CHECK(false);
    return false;
}

static void tick(struct mem_node *node, uint64_t now)
{
    const struct mem_step step = mem_node_time(node, now);
    CHECK(step.result == VSR_OK && step.consumed == 1);
}

static bool steady(struct mem_node **nodes)
{
    for (size_t i = 0; i < NODES; i++) {
        const struct vsr_status current = status(nodes[i]);
        if (current.state != VSR_STATE_NORMAL || current.epoch != 1 ||
            current.configuration->phase != VSR_EPOCH_STEADY)
            return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    (void)argv;
    CHECK(argc == 1);
    static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                     {2, VSR_MEMBER_FULL, 0},
                                                     {3, VSR_MEMBER_FULL, 0},
                                                     {4, VSR_MEMBER_FULL, 0},
                                                     {5, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership genesis = {0, members, NODES, 2};
    const struct vsr_membership next = {1, members, NODES, 2};
    const struct vsr_request request = {
        {{7, 1}, 1}, 0, VSR_REQUEST_RECONFIGURE, 0, &next};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, 1, &request, 1};
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[NODES];
    uint64_t now = 0;
    for (uint32_t i = 0; i < NODES; i++) {
        const struct vsr_options options =
            mem_options((uint64_t)i + 1, &genesis);
        nodes[i] = mem_cluster_add(cluster, &options);
        tick(nodes[i], now);
    }
    CHECK(!drive(cluster, nodes, false));
    CHECK(mem_node_event(nodes[PRIMARY], &event).consumed == 1);

    /* The asked member has learned the epoch, but the history through its
     * boundary is still on the way when the discovery reaches it. */
    while (!drive(cluster, nodes, true)) {
        CHECK(now < 1000);
        now += 5;
        for (size_t i = 0; i < NODES; i++)
            if (i != ASKED)
                tick(nodes[i], now);
    }
    CHECK(status(nodes[ASKED]).epoch == 1);
    CHECK(status(nodes[ASKED]).committed == 0);
    CHECK(status(nodes[ASKED]).configuration->phase == VSR_EPOCH_TRANSFERRING);

    for (unsigned round = 0; !steady(nodes); round++) {
        CHECK(round < 1000);
        now += 5;
        for (size_t i = 0; i < NODES; i++)
            tick(nodes[i], now);
        (void)drive(cluster, nodes, false);
    }
    mem_cluster_destroy(cluster);
    return 0;
}
