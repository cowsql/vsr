#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* A replica outside the group waits for the promises of an epoch that the group
 * has left (docs/protocol.md "Epoch handoff and witnesses"). A learner and a
 * removed member end their handoff on EPOCH_STARTED alone, and ask for it with
 * START_EPOCH. The members that owed the answer were in the next epoch and
 * dropped the question, so both stayed TRANSITIONING for good (the scheduler's
 * seed 10 with profile 160).
 *
 * Epoch 1 removes member 4, and replica 5 is a learner. The promises of epoch 1
 * to both are lost. Then epoch 2 comes, with the members of epoch 1.
 *
 * - waits: both installed epoch 1. The learner follows into epoch 2 and ends
 *   WARMING and STEADY there. Member 4 hands over until epoch 2 comes, and then
 *   retires, since neither group of epoch 2 names it.
 * - bare: member 4 heard of epoch 1 and never got the history through its
 *   boundary.
 * - ahead: member 4 holds the boundary of epoch 2 as committed and hasn't read
 *   it yet when it hears of epoch 2, so there is no history to wait for. */

enum { P, Q, S, REMOVED, LEARNER, NODES }; /* P leads view 0 of each epoch. */
enum { EVERYONE = (1 << NODES) - 1 };
enum fate { DELIVER, HOLD, LOSE };

static const struct vsr_member members[] = {{P + 1, VSR_MEMBER_FULL, 0},
                                            {Q + 1, VSR_MEMBER_FULL, 0},
                                            {S + 1, VSR_MEMBER_FULL, 0},
                                            {REMOVED + 1, VSR_MEMBER_FULL, 0}};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint64_t client;
    uint64_t boundary;    /* Of epoch 2, once it is known. */
    bool bare;            /* Nothing of epoch 1's history reaches REMOVED. */
    bool only_p;          /* REMOVED hears from P alone. */
    bool committed_offer; /* Deliver the old-epoch fixture before P enters. */
} g;

static uint32_t bit(uint32_t i)
{
    return UINT32_C(1) << i;
}

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool in(uint32_t i, uint32_t state, uint64_t epoch, uint32_t phase)
{
    const struct vsr_status s = status(i);
    return s.state == state && s.epoch == epoch &&
           s.configuration->phase == phase;
}

static enum fate fate(const struct vsr_message *m, uint32_t to)
{
    if (m->type == VSR_MSG_EPOCH_STARTED && m->epoch == 1 && to >= REMOVED)
        return LOSE;
    if (g.bare && to == REMOVED &&
        (m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT ||
         m->type == VSR_MSG_NEW_STATE || m->type == VSR_MSG_LOG))
        return LOSE;
    if (g.only_p && to == REMOVED && m->from != P + 1)
        return LOSE;
    return g.committed_offer && to == P && m->epoch == 1 &&
                   m->type == VSR_MSG_PREPARE_OK && m->number >= g.boundary
               ? HOLD
               : DELIVER;
}

/* Keep the reading of a log that already holds epoch 2's boundary. */
static bool outstanding(uint32_t i, const struct vsr_op *op)
{
    if (i != REMOVED || g.boundary == 0 || op->type != VSR_OP_LOAD)
        return false;
    const struct vsr_store_read *read = op->data;
    return read->type == VSR_LOAD_LOG && status(i).committed >= g.boundary;
}

/* Steps every replica and the network until only waiting messages are left. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            if (g.nodes[i] == NULL)
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                if (outstanding(i, mem_node_effect(g.nodes[i], j)))
                    continue;
                if (mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, i, &to);
            const enum fate f = fate(m, (uint32_t)to - 1);
            if (f == LOSE)
                mem_cluster_drop(g.cluster, i);
            else if (f == HOLD)
                continue;
            else {
                const bool fixture = g.committed_offer && to == REMOVED + 1 &&
                                     m->from == P + 1 && m->epoch == 1 &&
                                     m->number >= g.boundary &&
                                     m->type == VSR_MSG_NEW_STATE;
                if (!(fixture ? mem_cluster_deliver_offer_as_committed(
                                    g.cluster, i, g.boundary)
                              : mem_cluster_deliver(g.cluster, i)))
                    continue;
            }
            progress = true;
            break;
        }
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Time passes for some replicas only. */
static void run(uint32_t ticks, uint32_t some)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++) {
            if ((some & bit(i)) == 0 || g.nodes[i] == NULL)
                continue;
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

#define UNTIL(some, predicate)                                                 \
    do {                                                                       \
        for (uint32_t tick = 0; !(predicate); tick++) {                        \
            CHECK(tick < 400);                                                 \
            run(1, some);                                                      \
        }                                                                      \
    } while (0)

static void submit(uint32_t type, const void *body)
{
    const uint64_t client = ++g.client;
    const struct vsr_request rq = {
        {{client, 1}, 1}, status(P).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &rq, 1};
    CHECK(mem_node_event(g.nodes[P], &event).consumed == 1);
    pump();
}

static void write_some(uint32_t count)
{
    const struct vsr_span span = {"text", 4};
    const struct vsr_blob body = {&span, 4, 1, 0};
    for (uint32_t i = 0; i < count; i++)
        submit(VSR_REQUEST_COMMAND, &body);
}

static void reconfigure(uint64_t epoch)
{
    const struct vsr_membership next = {epoch, members, 3, 1};
    submit(VSR_REQUEST_RECONFIGURE, &next);
}

static bool group_steady(uint64_t epoch)
{
    return in(P, VSR_STATE_NORMAL, epoch, VSR_EPOCH_STEADY) &&
           in(Q, VSR_STATE_NORMAL, epoch, VSR_EPOCH_STEADY) &&
           in(S, VSR_STATE_NORMAL, epoch, VSR_EPOCH_STEADY);
}

/* A retired replica stays so after a crash, and says nothing more. */
static void stays_retired(uint32_t i)
{
    const struct vsr_status before = status(i);
    const uint32_t phase = before.configuration->phase;
    /* A replicated store writes back on its own. */
    mem_node_flush(g.nodes[i]);
    mem_node_crash(g.nodes[i]);
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){i + 1, 2}) == VSR_OK);
    for (uint32_t k = 0; k < 60; k++) {
        run(1, EVERYONE);
        for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++)
            CHECK(mem_node_effect(g.nodes[i], j)->type != VSR_OP_SEND);
    }
    CHECK(in(i, VSR_STATE_RETIRED, before.epoch, phase));
    CHECK(status(i).committed == before.committed);
}

/* Epoch 0 runs, and replica 5 warms up. */
static void start(uint32_t durability)
{
    const struct vsr_membership seed = {0, members, 4, 1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options(i + 1, &seed);
        options.durability = durability;
        options.limits.log_cache_entries = 4;
        options.limits.batch_entries = 2;
        if (i == LEARNER) {
            options.start_mode = VSR_START_JOIN;
            options.join_role = VSR_MEMBER_FULL;
        }
        g.nodes[i] = mem_cluster_add(g.cluster, &options);
    }
    run(1, EVERYONE);
    write_some(2);
    UNTIL(EVERYONE, status(LEARNER).state == VSR_STATE_WARMING &&
                        status(LEARNER).applied == 2 &&
                        status(REMOVED).applied == 2);
}

static void waits(uint32_t durability)
{
    start(durability);
    reconfigure(1);
    UNTIL(EVERYONE,
          group_steady(1) &&
              in(REMOVED, VSR_STATE_TRANSITIONING, 1, VSR_EPOCH_INSTALLED) &&
              in(LEARNER, VSR_STATE_TRANSITIONING, 1, VSR_EPOCH_INSTALLED));
    /* Epoch 1's previous group names member 4, which hands over first. */
    run(60, EVERYONE);
    CHECK(in(REMOVED, VSR_STATE_TRANSITIONING, 1, VSR_EPOCH_INSTALLED));

    reconfigure(2);
    UNTIL(EVERYONE, group_steady(2));
    write_some(1);
    const uint64_t committed = status(P).committed;
    UNTIL(EVERYONE, in(LEARNER, VSR_STATE_WARMING, 2, VSR_EPOCH_STEADY) &&
                        status(LEARNER).applied == committed);
    UNTIL(EVERYONE, status(REMOVED).state == VSR_STATE_RETIRED);
    CHECK(in(REMOVED, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING));
    CHECK(status(REMOVED).committed < status(P).transition_op);
    stays_retired(REMOVED);
    CHECK(in(LEARNER, VSR_STATE_WARMING, 2, VSR_EPOCH_STEADY));
    mem_cluster_destroy(g.cluster);
}

static void bare(uint32_t durability)
{
    start(durability);
    g.bare = true;
    reconfigure(1);
    UNTIL(EVERYONE, group_steady(1) && in(REMOVED, VSR_STATE_TRANSITIONING, 1,
                                          VSR_EPOCH_TRANSFERRING));
    CHECK(status(REMOVED).committed < status(REMOVED).transition_op);
    reconfigure(2);
    g.bare = false;
    UNTIL(EVERYONE, group_steady(2));
    UNTIL(EVERYONE, status(REMOVED).state == VSR_STATE_RETIRED);
    CHECK(in(REMOVED, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING));
    stays_retired(REMOVED);
    mem_cluster_destroy(g.cluster);
}

static void ahead(uint32_t durability)
{
    start(durability);
    g.bare = true;
    reconfigure(1);
    UNTIL(EVERYONE, group_steady(1) && in(REMOVED, VSR_STATE_TRANSITIONING, 1,
                                          VSR_EPOCH_TRANSFERRING));
    write_some(5);

    /* Keep P in epoch 1 by holding the votes. Supply the commitment in the
     * receiver's copy of P's real offer and chunks, so member 4 holds the
     * boundary before it hears the next descriptor. P no longer serves an
     * old-epoch offer after committing RECONFIGURE. */
    g.boundary = status(P).committed + 1;
    g.committed_offer = true;
    reconfigure(2);
    CHECK(status(P).epoch == 1 && status(P).committed + 1 == g.boundary);
    g.bare = false;
    g.only_p = true;
    UNTIL(bit(REMOVED), status(REMOVED).committed == g.boundary);
    run(60, bit(REMOVED));
    CHECK(status(REMOVED).epoch == 1);

    g.committed_offer = false;
    g.only_p = false;
    UNTIL(EVERYONE, group_steady(2));
    UNTIL(EVERYONE, status(REMOVED).state == VSR_STATE_RETIRED);
    CHECK(in(REMOVED, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING));
    CHECK(status(REMOVED).committed == g.boundary);
    stays_retired(REMOVED);
    mem_cluster_destroy(g.cluster);
}

#define BOTH(schedule)                                                         \
    do {                                                                       \
        schedule(VSR_DURABLE);                                                 \
        schedule(VSR_REPLICATED);                                              \
    } while (0)

int main(void)
{
    BOTH(waits);
    BOTH(bare);
    BOTH(ahead);
    return 0;
}
