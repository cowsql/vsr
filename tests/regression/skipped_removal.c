#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* A member that was away while the group removed it, and moved on once more,
 * learns the later epoch directly (docs/protocol.md "Epoch handoff and
 * witnesses"). Neither group of that epoch names it, so it passed for a learner
 * and followed the group for good (the scheduler's seed 515 with profile 160).
 * Its own configuration still names it, so it must retire. One that really was
 * never a member must not.
 *
 * Epoch 1 removes member 4.
 *
 * - away: member 4 and the learner, replica 5, learn epoch 2 directly. The
 *   member retires and the learner follows.
 * - storeless: epoch 1 still names member 4, and epoch 2 removes it. It starts
 *   in epoch 3, without a store and with epoch 1 as its seed.
 * - unknowing: epoch 1 admits replica 5 and epoch 2 removes it, both while it is
 *   away, and it learns epoch 3. It never knew that it was a member, so it goes
 *   on as a learner.
 * - onward: epoch 3 comes before the record that retires member 4 is stored. It
 *   retires nonetheless, though its configuration is then epoch 2, which never
 *   named it.
 * - donor: member 4 is back before epoch 2. The previous group of epoch 1 names
 *   it, so it copies the history and hands over before it retires. */

enum { P, Q, S, AWAY, LEARNER, NODES }; /* P leads view 0 of each epoch. */
enum { EVERYONE = (1 << NODES) - 1, PRESENT = (1 << AWAY) - 1 };
enum fate { DELIVER, HOLD, LOSE };

static const struct vsr_member members[] = {{P + 1, VSR_MEMBER_FULL, 0},
                                            {Q + 1, VSR_MEMBER_FULL, 0},
                                            {S + 1, VSR_MEMBER_FULL, 0},
                                            {AWAY + 1, VSR_MEMBER_FULL, 0}};

static const struct vsr_member admitting[] = {
    {P + 1, VSR_MEMBER_FULL, 0},
    {Q + 1, VSR_MEMBER_FULL, 0},
    {S + 1, VSR_MEMBER_FULL, 0},
    {LEARNER + 1, VSR_MEMBER_FULL, 0}};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint64_t client;
    bool away;      /* AWAY and LEARNER hear nothing, and a COMMIT waits. */
    bool slow;      /* AWAY's stores of epoch 2 don't complete. */
    bool warmed;    /* AWAY was seen WARMING after it came back. */
    bool installed; /* AWAY was seen INSTALLED. */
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
    if (!g.away || (m->from <= AWAY && to < AWAY))
        return DELIVER;
    return to == AWAY && m->type == VSR_MSG_COMMIT ? HOLD : LOSE;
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
                if (g.slow && i == AWAY && status(i).epoch == 2 &&
                    mem_node_effect(g.nodes[i], j)->type == VSR_OP_STORE)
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
            else if (f == HOLD || !mem_cluster_deliver(g.cluster, i))
                continue;
            progress = true;
            break;
        }
        mem_cluster_check(g.cluster);
        if (g.nodes[AWAY] != NULL) {
            const struct vsr_status s = status(AWAY);
            g.installed |= s.configuration->phase == VSR_EPOCH_INSTALLED;
            g.warmed |= s.state == VSR_STATE_WARMING && s.epoch > 1;
        }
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

/* The group goes into an epoch of the first count of some members. */
static void reconfigure(uint64_t epoch, const struct vsr_member *group,
                        uint32_t count)
{
    const struct vsr_membership next = {epoch, group, count, 1};
    submit(VSR_REQUEST_RECONFIGURE, &next);
    UNTIL(PRESENT, in(P, VSR_STATE_NORMAL, epoch, VSR_EPOCH_STEADY) &&
                       in(Q, VSR_STATE_NORMAL, epoch, VSR_EPOCH_STEADY) &&
                       in(S, VSR_STATE_NORMAL, epoch, VSR_EPOCH_STEADY));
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

static void add(uint32_t i, uint32_t durability,
                const struct vsr_membership *seed, uint32_t mode)
{
    struct vsr_options options = mem_options(i + 1, seed);
    options.durability = durability;
    options.start_mode = mode;
    options.join_role =
        mode == VSR_START_JOIN ? VSR_MEMBER_FULL : VSR_MEMBER_NONE;
    g.nodes[i] = mem_cluster_add(g.cluster, &options);
}

/* Epoch 0 of four members, one of which may never have started. */
static void start(uint32_t durability, uint32_t count)
{
    const struct vsr_membership seed = {0, members, 4, 1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++)
        add(i, durability, &seed,
            i == LEARNER ? VSR_START_JOIN : VSR_START_NEW);
    g.away = count < AWAY + 1;
    run(1, EVERYONE);
    write_some(2);
}

/* Both miss what follows, and a COMMIT of epoch 0 to AWAY is late. */
static void go_away(void)
{
    UNTIL(EVERYONE, status(LEARNER).state == VSR_STATE_WARMING &&
                        status(LEARNER).applied == 2 &&
                        status(AWAY).applied == 2);
    g.away = true;
    write_some(1);
    run(20, PRESENT);
}

static void away(uint32_t durability)
{
    start(durability, NODES);
    go_away();
    reconfigure(1, members, 3);
    reconfigure(2, members, 3);
    write_some(1);
    CHECK(in(AWAY, VSR_STATE_NORMAL, 0, VSR_EPOCH_STEADY));
    CHECK(in(LEARNER, VSR_STATE_WARMING, 0, VSR_EPOCH_STEADY));

    g.away = false;
    UNTIL(EVERYONE, status(AWAY).state == VSR_STATE_RETIRED);
    CHECK(in(AWAY, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING));
    CHECK(status(AWAY).committed < status(P).transition_op && !g.warmed);
    const uint64_t committed = status(P).committed;
    UNTIL(EVERYONE, in(LEARNER, VSR_STATE_WARMING, 2, VSR_EPOCH_STEADY) &&
                        status(LEARNER).applied == committed);
    stays_retired(AWAY);
    CHECK(in(LEARNER, VSR_STATE_WARMING, 2, VSR_EPOCH_STEADY));
    mem_cluster_destroy(g.cluster);
}

static void unknowing(uint32_t durability)
{
    start(durability, NODES);
    go_away();
    reconfigure(1, admitting, 4);
    reconfigure(2, members, 3);
    reconfigure(3, members, 3);
    CHECK(in(LEARNER, VSR_STATE_WARMING, 0, VSR_EPOCH_STEADY));

    g.away = false;
    UNTIL(EVERYONE, in(LEARNER, VSR_STATE_WARMING, 3, VSR_EPOCH_STEADY));
    run(60, EVERYONE);
    CHECK(in(LEARNER, VSR_STATE_WARMING, 3, VSR_EPOCH_STEADY));
    mem_cluster_destroy(g.cluster);
}

static void storeless(uint32_t durability)
{
    const struct vsr_membership seed = {1, members, 4, 1};
    start(durability, AWAY);
    reconfigure(1, members, 4);
    reconfigure(2, members, 3);
    reconfigure(3, members, 3);

    g.away = false;
    add(AWAY, durability, &seed, VSR_START_RECOVER);
    UNTIL(EVERYONE, status(AWAY).state == VSR_STATE_RETIRED);
    CHECK(in(AWAY, VSR_STATE_RETIRED, 3, VSR_EPOCH_TRANSFERRING));
    CHECK(!g.warmed);
    stays_retired(AWAY);
    mem_cluster_destroy(g.cluster);
}

static void onward(uint32_t durability)
{
    start(durability, NODES);
    go_away();
    reconfigure(1, members, 3);
    reconfigure(2, members, 3);
    g.away = false;
    g.slow = true;
    UNTIL(EVERYONE, status(AWAY).epoch == 2);
    run(30, EVERYONE);
    CHECK(status(AWAY).state != VSR_STATE_RETIRED);

    reconfigure(3, members, 3);
    const struct vsr_status told = status(P);
    const struct vsr_message message = {{1, 1},
                                        3,
                                        0,
                                        P + 1,
                                        VSR_MSG_NEW_EPOCH,
                                        0,
                                        told.transition_op,
                                        told.configuration};
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &message, 1};
    CHECK(mem_node_event(g.nodes[AWAY], &event).consumed == 1);
    run(1, EVERYONE);
    CHECK(status(AWAY).state != VSR_STATE_RETIRED);
    g.slow = false;
    UNTIL(EVERYONE, status(AWAY).state == VSR_STATE_RETIRED);
    CHECK(in(AWAY, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING));
    CHECK(!g.warmed);
    stays_retired(AWAY);
    mem_cluster_destroy(g.cluster);
}

static void donor(uint32_t durability)
{
    start(durability, NODES);
    go_away();
    reconfigure(1, members, 3);
    CHECK(in(AWAY, VSR_STATE_NORMAL, 0, VSR_EPOCH_STEADY));

    g.away = false;
    UNTIL(EVERYONE, status(AWAY).state == VSR_STATE_RETIRED);
    CHECK(in(AWAY, VSR_STATE_RETIRED, 1, VSR_EPOCH_STEADY));
    CHECK(g.installed && status(AWAY).applied >= status(P).transition_op);
    stays_retired(AWAY);
    mem_cluster_destroy(g.cluster);
}

#define BOTH(schedule)                                                         \
    do {                                                                       \
        schedule(VSR_DURABLE);                                                 \
        schedule(VSR_REPLICATED);                                              \
    } while (0)

int main(void)
{
    BOTH(away);
    BOTH(unknowing);
    BOTH(storeless);
    BOTH(onward);
    BOTH(donor);
    return 0;
}
