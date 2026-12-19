#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A witness that one epoch makes a full member, and that the next one demotes
 * or removes before it installed the first, installs the next one
 * (docs/protocol.md "Epoch handoff and witnesses"). It never had application
 * state, so nothing of it can reach the boundary.
 *
 * Origin: `tests/fuzzy/cluster 2282 1 600 quiet 160`, at the time. The
 * installation waited for the application of every member that was full in the
 * previous epoch. The witness had the whole history and stayed TRANSITIONING in
 * phase TRANSFERRING for good.
 *
 * Epoch 0 is the full members 1, 2 and 3 and the witness 4, with f = 1. Epoch 1
 * makes 4 full, and epoch 2 makes it a witness again or leaves it out. The
 * others go through both epochs without it: every message from and to it is
 * lost, from the start or from when it has entered epoch 1. Then it hears them
 * again.
 *
 * The other side of the rule, waits: 4 is full from the start, and epoch 1
 * demotes or removes it. It has an application, so it doesn't install epoch 1
 * before that has run through the boundary and the results are stored: until
 * then it may be a donor for the new group. */

enum { WITNESS = 3, NODES = 4 };
enum cut { NONE, ALL, IN_EPOCH_1 };
enum hold { NOTHING, APPLY, RESULTS };

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    enum cut cut;
    enum hold hold; /* Effects of member 4 that don't complete. */
    uint64_t now;
} g;

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool lost(const struct vsr_message *message, uint64_t to)
{
    if (message->from != WITNESS + 1 && to != WITNESS + 1)
        return false;
    return g.cut == ALL || (g.cut == IN_EPOCH_1 && status(WITNESS).epoch == 1);
}

static bool deliver(void)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(g.cluster, i, &to);
        if (lost(message, to)) {
            mem_cluster_drop(g.cluster, i);
            return true;
        }
        if (mem_cluster_deliver(g.cluster, i))
            return true;
    }
    return false;
}

static bool held(uint32_t i, size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[i], effect);
    if (i != WITNESS || g.hold == NOTHING)
        return false;
    if (op->type == VSR_OP_APPLY)
        return g.hold == APPLY;
    if (op->type == VSR_OP_STORE) {
        const struct vsr_store *store = op->data;
        for (uint32_t k = 0; k < store->count; k++)
            if (store->changes[k].type == VSR_STORE_CLIENTS)
                return g.hold == RESULTS;
    }
    return false;
}

/* Steps every member and the network until nothing is left. */
static void pump(void)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                if (!held(i, j) &&
                    mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        progress |= deliver();
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++) {
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

static bool steady(uint32_t i, uint32_t state, uint64_t epoch)
{
    const struct vsr_status s = status(i);
    return s.state == state && s.epoch == epoch &&
           s.configuration->phase == VSR_EPOCH_STEADY;
}

/* The answer of member 1, which leads view 0 of every epoch. */
static void submit(uint64_t client, uint32_t type, const void *body)
{
    const struct vsr_request rq = {
        {{client, 1}, 1}, status(0).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &rq, 1};
    bool ok = false;
    CHECK(mem_node_event(g.nodes[0], &event).consumed == 1);
    run(12);
    for (size_t i = 0; i < mem_node_replies(g.nodes[0]); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(g.nodes[0], i, &route);
        ok |= route == client && reply->status == VSR_REPLY_OK;
    }
    CHECK(ok);
}

static void write_one(uint64_t client)
{
    const struct vsr_span span = {"write", 5};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(client, VSR_REQUEST_COMMAND, &body);
}

static void reconfigure(const struct vsr_member *members, uint32_t count)
{
    const struct vsr_membership next = {status(0).epoch + 1, members, count, 1};
    submit(900 + next.epoch, VSR_REQUEST_RECONFIGURE, &next);
    for (uint32_t i = 0; i < WITNESS; i++)
        CHECK(steady(i, VSR_STATE_NORMAL, next.epoch));
}

static const struct vsr_member before[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_FULL, 0},
                                                {4, VSR_MEMBER_WITNESS, 0}};
static const struct vsr_member promoted[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                  {2, VSR_MEMBER_FULL, 0},
                                                  {3, VSR_MEMBER_FULL, 0},
                                                  {4, VSR_MEMBER_FULL, 0}};

static void start(const struct vsr_member *members, uint32_t durability)
{
    const struct vsr_membership seed = {0, members, NODES, 1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &seed);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    write_one(50);
}

static void scenario(enum cut cut, bool removed, uint32_t durability)
{
    start(before, durability);
    g.cut = cut;
    reconfigure(promoted, NODES);
    write_one(51);
    CHECK(status(WITNESS).epoch == (cut == IN_EPOCH_1));
    CHECK(status(WITNESS).role == VSR_MEMBER_WITNESS);
    if (cut == IN_EPOCH_1)
        CHECK(status(WITNESS).configuration->phase == VSR_EPOCH_TRANSFERRING);
    reconfigure(before, removed ? WITNESS : NODES);
    const uint64_t boundary = status(0).committed;
    write_one(52);

    g.cut = NONE;
    run(200);
    const struct vsr_status s = status(WITNESS);
    const uint32_t state = removed ? VSR_STATE_RETIRED : VSR_STATE_NORMAL;
    if (!steady(WITNESS, state, 2))
        fprintf(stderr, "member 4: state %u epoch %u phase %u committed %u\n",
                s.state, (unsigned)s.epoch, s.configuration->phase,
                (unsigned)s.committed);
    CHECK(steady(WITNESS, state, 2));
    CHECK(s.role == VSR_MEMBER_WITNESS);
    CHECK(s.applied == 0);
    CHECK(s.committed >= boundary);
    write_one(53);
    if (!removed)
        CHECK(status(WITNESS).committed == status(0).committed);
    mem_cluster_destroy(g.cluster);
}

static void waits(bool removed, uint32_t durability)
{
    start(promoted, durability);
    const uint64_t boundary = status(0).committed + 1;
    g.hold = APPLY;
    reconfigure(before, removed ? WITNESS : NODES);
    for (; g.hold != NOTHING; g.hold = g.hold == APPLY ? RESULTS : NOTHING) {
        run(40);
        const struct vsr_status s = status(WITNESS);
        CHECK(s.epoch == 1 && s.committed == boundary);
        CHECK(s.state == VSR_STATE_TRANSITIONING);
        CHECK(s.configuration->phase == VSR_EPOCH_TRANSFERRING);
        CHECK(s.role == VSR_MEMBER_FULL);
        CHECK(s.applied == (g.hold == APPLY ? boundary - 1 : boundary));
    }
    run(40);
    CHECK(steady(WITNESS, removed ? VSR_STATE_RETIRED : VSR_STATE_NORMAL, 1));
    write_one(51);
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    static const uint32_t policies[] = {VSR_DURABLE, VSR_REPLICATED};
    for (uint32_t i = 0; i < 2; i++) {
        scenario(ALL, false, policies[i]);
        scenario(IN_EPOCH_1, false, policies[i]);
        scenario(ALL, true, policies[i]);
        scenario(IN_EPOCH_1, true, policies[i]);
        waits(false, policies[i]);
        waits(true, policies[i]);
    }
    return 0;
}
