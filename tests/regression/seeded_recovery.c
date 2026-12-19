#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A member that starts with RECOVER, no store and the current membership as its
 * seed recovers from a quorum, installs the epoch and votes (docs/protocol.md
 * "Epoch handoff and witnesses": "Once installed, a new member can enter NORMAL
 * with phase INSTALLED and contribute to new-epoch quorums").
 *
 * Origin: `tests/fuzzy/iocluster 52 1 200 quiet 188` and `6 1 200 quiet 1727`.
 * Discovery adopted the epoch and started the quorum recovery without telling
 * the epoch module, so the member had the whole history and stayed TRANSITIONING
 * in phase TRANSFERRING for good.
 *
 * Epoch 0 is members 1, 2 and 3. Epoch 1 adds member 4, with f = 1, and gets
 * STEADY without it. Member 4 then starts as above: the memory cluster keeps the
 * seed of a replica's first start, and an earlier run whose store was lost would
 * leave nothing for this one to find. It votes, loses its store and starts so
 * once more.
 *
 * - seeded is that schedule.
 * - faultless is the same start in an epoch 1 with f = 0. The member stays
 *   RECOVERING ("If f=0, an absent or replicated-mode store cannot obtain n
 *   responses from n-1 peers"): one donor may lack an entry that the member
 *   proposed as primary, and it would propose another in its place.
 *
 * Each runs for both durability policies. */

enum { SEEDED = 3, NODES = 4 };

static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                 {2, VSR_MEMBER_FULL, 0},
                                                 {3, VSR_MEMBER_FULL, 0},
                                                 {4, VSR_MEMBER_FULL, 0}};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
} g;

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool alive(uint32_t i)
{
    return g.nodes[i] != NULL && mem_node_alive(g.nodes[i]);
}

static void tick(uint32_t i)
{
    uint32_t tries = 0;
    while (mem_node_time(g.nodes[i], g.now).consumed == 0)
        CHECK(++tries < 1000);
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++)
            if (alive(i))
                tick(i);
        CHECK(mem_cluster_run(g.cluster, 100000) < 100000);
    }
}

static bool steady(uint32_t i)
{
    const struct vsr_status s = status(i);
    return s.state == VSR_STATE_NORMAL && s.epoch == 1 &&
           s.configuration->phase == VSR_EPOCH_STEADY;
}

/* Member 1 leads view 0 of both epochs and never stops. */
static bool answered(uint64_t client)
{
    for (size_t i = 0; i < mem_node_replies(g.nodes[0]); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(g.nodes[0], i, &route);
        if (route == client && reply->status == VSR_REPLY_OK)
            return true;
    }
    return false;
}

static void submit(uint64_t client, uint32_t type, const void *body)
{
    const struct vsr_request rq = {
        {{client, 1}, 1}, status(0).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &rq, 1};
    CHECK(mem_node_event(g.nodes[0], &event).consumed == 1);
    run(12);
    CHECK(answered(client));
}

static void check_write(uint64_t client)
{
    const struct vsr_span span = {"write", 5};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(client, VSR_REQUEST_COMMAND, &body);
}

/* Member 4 has started without a store. Once it is a member again, no write
 * commits without it while member 3 is away: the quorum is three. */
static void check_recovers(uint64_t client)
{
    run(60);
    const struct vsr_status s = status(SEEDED);
    if (!steady(SEEDED))
        fprintf(stderr, "member 4: state %u phase %u committed %u of %u\n",
                s.state, s.configuration->phase, (unsigned)s.committed,
                (unsigned)status(0).committed);
    CHECK(steady(SEEDED));
    CHECK(s.role == VSR_MEMBER_FULL);
    CHECK(s.committed == status(0).committed);
    CHECK(s.applied == status(0).committed);

    mem_node_crash(g.nodes[2]);
    check_write(client);
    CHECK(status(0).view == 0);
    CHECK(status(SEEDED).applied == status(0).committed);
    CHECK(mem_node_restart(g.nodes[2], (struct vsr_id){client, 1}) == VSR_OK);
    run(60);
    CHECK(steady(2));
}

/* Epoch 1 has started without member 4, which starts with it as its seed. */
static void start(uint32_t durability, uint32_t faults)
{
    const struct vsr_membership first = {0, members, 3, 1};
    const struct vsr_membership second = {1, members, 4, faults};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < first.count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &first);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    check_write(50);
    submit(51, VSR_REQUEST_RECONFIGURE, &second);
    if (faults != 0) {
        for (uint32_t i = 0; i < first.count; i++)
            CHECK(steady(i));
        check_write(52);
    }

    struct vsr_options o = mem_options(SEEDED + 1, &second);
    o.durability = durability;
    o.start_mode = VSR_START_RECOVER;
    g.nodes[SEEDED] = mem_cluster_add(g.cluster, &o);
}

static void seeded(uint32_t durability)
{
    start(durability, 1);
    check_recovers(60);

    mem_node_crash(g.nodes[SEEDED]);
    mem_node_lose_disk(g.nodes[SEEDED]);
    CHECK(mem_node_restart(g.nodes[SEEDED], (struct vsr_id){900, 1}) == VSR_OK);
    check_recovers(61);
    mem_cluster_destroy(g.cluster);
}

static void faultless(uint32_t durability)
{
    start(durability, 0);
    for (uint32_t k = 0; k < 200; k++) {
        run(1);
        CHECK(status(SEEDED).state == VSR_STATE_WARMING ||
              status(SEEDED).state == VSR_STATE_RECOVERING);
    }
    CHECK(status(SEEDED).epoch == 1);
    CHECK(status(SEEDED).state == VSR_STATE_RECOVERING);
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    seeded(VSR_DURABLE);
    seeded(VSR_REPLICATED);
    faultless(VSR_DURABLE);
    faultless(VSR_REPLICATED);
    return 0;
}
