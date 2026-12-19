#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* A replica with a store asked only the groups of that store for the way to a
 * later epoch. While it was down all of them can have retired, and a retired
 * member answers nothing, so it never found its group (the scheduler's seed 27
 * with profile 160). The host starts it again with a seed that names a
 * current member, and it asks the members of that seed
 * (docs/vsr-api.md "Initialization",
 * docs/design/decisions/restarted-replica-asks-its-seed.md).
 *
 * The group starts as replicas 1, 2 and 3. Replicas 4, 5 and 6 are learners.
 *
 * - learner: replica 6 knows epoch 1. While it is down, a disjoint group takes
 *   over that names it. Also with the first member of its seed stopped.
 * - late: replica 6 misses epoch 1, a disjoint group that doesn't name it, and the
 *   next group names it. That group tolerates one such member
 *   (docs/design/decisions/late-learner-counts-as-unavailable.md): it serves without
 *   replica 6, which still runs and hears of nothing until it is started again.
 * - replaced: replica 3 is in every group while all the others are replaced one
 *   by one.
 * - left_out: epoch 1 removes replica 3, and epoch 2 everyone else that it knew.
 *   It retires, and then asks nothing, whatever its next seed.
 * - old_seed: a seed that isn't newer than the store asks nothing.
 * - beside: the members of the seed are still learners of the replica's own epoch.
 *   It goes on following that epoch, whatever they answer.
 * - paced: one question each retry_ns, to each member in turn, at the deadline that
 *   the core reports.
 * - held: no question, and no deadline for one, without a free operation, with the
 *   hard state's STORE under way, or while the replica still restores its
 *   application (STARTING). The host's oracle H11 checks each step.
 *
 * replaced and left_out run with each record that the replica can restart from. In
 * VIEW_CHANGE and RECOVERING it also starts with its old seed first, and stays
 * lost: the messages of those states get no answer from a later group. */

enum { NODES = 6, RETRY = 5 };
enum { NOTHING = VSR_OP_RELEASE + 1 }; /* No type of effect. */

static const struct vsr_member m123[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_member m124[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {4, VSR_MEMBER_FULL, 0}};
static const struct vsr_member m234[] = {
    {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}, {4, VSR_MEMBER_FULL, 0}};
static const struct vsr_member m345[] = {
    {3, VSR_MEMBER_FULL, 0}, {4, VSR_MEMBER_FULL, 0}, {5, VSR_MEMBER_FULL, 0}};
static const struct vsr_member m45[] = {{4, VSR_MEMBER_FULL, 0},
                                        {5, VSR_MEMBER_FULL, 0}};
static const struct vsr_member m456[] = {
    {4, VSR_MEMBER_FULL, 0}, {5, VSR_MEMBER_FULL, 0}, {6, VSR_MEMBER_FULL, 0}};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES + 1]; /* By replica. */
    struct vsr_membership group;
    uint64_t now;
    uint64_t client;
    uint64_t run;
    uint64_t subject; /* The replica that asks. */
    uint64_t last;    /* The replica that it asked last. */
    uint64_t at;      /* When that question left. */
    uint32_t asked;   /* Discoveries that it sent. */
    uint32_t held;    /* The type of its effects that wait, or NOTHING. */
    uint32_t cut;     /* Replicas that hear and reach nobody. */
} g;

static uint32_t bit(uint64_t replica)
{
    return UINT32_C(1) << (replica - 1);
}

static struct vsr_status status(uint64_t replica)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[replica]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool in(uint64_t replica, uint32_t state, uint64_t epoch, uint32_t phase)
{
    const struct vsr_status s = status(replica);
    return s.state == state && s.epoch == epoch &&
           s.configuration->phase == phase;
}

static bool reachable(uint64_t replica)
{
    return mem_node_alive(g.nodes[replica]) && (g.cut & bit(replica)) == 0;
}

static bool discovers(const struct vsr_op *op)
{
    const struct vsr_message *m = op->data;
    return op->type == VSR_OP_SEND && m->type == VSR_MSG_GET_STATE &&
           ((const struct vsr_fetch *)m->body)->revision.sequence == 0;
}

/* Completes one effect, and counts it if it is a question. */
static bool complete(uint64_t replica)
{
    struct mem_node *node = g.nodes[replica];
    for (size_t j = 0; j < mem_node_effects(node); j++) {
        const struct vsr_op *op = mem_node_effect(node, j);
        const bool question = replica == g.subject && discovers(op);
        const uint64_t to = op->arg;
        if (replica == g.subject && op->type == g.held)
            continue;
        if (!mem_node_complete(node, j, VSR_IO_OK))
            continue;
        if (question) {
            g.asked++;
            g.last = to;
            g.at = g.now;
        }
        return true;
    }
    return false;
}

/* Steps every replica and the network until nothing is left to do. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint64_t i = 1; i <= NODES; i++) {
            if (!mem_node_alive(g.nodes[i]))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            if (complete(i))
                progress = true;
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, i, &to);
            if (!reachable(to) || !reachable(m->from))
                mem_cluster_drop(g.cluster, i);
            else if (!mem_cluster_deliver(g.cluster, i))
                continue;
            progress = true;
            break;
        }
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void advance(uint64_t now)
{
    g.now = now;
    for (uint64_t i = 1; i <= NODES; i++) {
        uint32_t tries = 0;
        if (!mem_node_alive(g.nodes[i]))
            continue;
        while (mem_node_time(g.nodes[i], g.now).consumed == 0)
            CHECK(++tries < 1000);
    }
    pump();
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++)
        advance(g.now + 1);
}

#define UNTIL(predicate)                                                       \
    do {                                                                       \
        for (uint32_t tick = 0; !(predicate); tick++) {                        \
            CHECK(tick < 600);                                                 \
            run(1);                                                            \
        }                                                                      \
    } while (0)

/* The primary of the current group, or 0. */
static uint64_t leader(void)
{
    for (uint64_t i = 1; i <= NODES; i++)
        if (reachable(i) && status(i).state == VSR_STATE_NORMAL &&
            status(i).epoch == g.group.epoch && status(i).primary == i)
            return i;
    return 0;
}

static void submit(uint32_t type, const void *body)
{
    UNTIL(leader() != 0);
    const uint64_t client = ++g.client;
    const uint64_t primary = leader();
    const struct vsr_request rq = {
        {{client, 1}, 1}, g.group.epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &rq, 1};
    CHECK(mem_node_event(g.nodes[primary], &event).consumed == 1);
    UNTIL(mem_node_replies(g.nodes[primary]) != 0 &&
          mem_node_reply(g.nodes[primary],
                         mem_node_replies(g.nodes[primary]) - 1, NULL)
                  ->request.client.hi == client);
}

static void write_some(uint32_t count)
{
    const struct vsr_span span = {"text", 4};
    const struct vsr_blob body = {&span, 4, 1, 0};
    for (uint32_t i = 0; i < count; i++)
        submit(VSR_REQUEST_COMMAND, &body);
}

/* Every reachable member serves the current group, and nobody else does. */
static bool settled(void)
{
    for (uint64_t i = 1; i <= NODES; i++) {
        bool member = false;
        for (uint32_t k = 0; k < g.group.count; k++)
            member |= g.group.members[k].id == i;
        if (!reachable(i))
            continue;
        if (member ? !in(i, VSR_STATE_NORMAL, g.group.epoch, VSR_EPOCH_STEADY)
                   : status(i).state != VSR_STATE_RETIRED &&
                         !in(i, VSR_STATE_WARMING, g.group.epoch,
                             VSR_EPOCH_STEADY))
            return false;
    }
    return leader() != 0;
}

static void change(const struct vsr_member *members, uint32_t count,
                   uint32_t faults)
{
    const struct vsr_membership next = {g.group.epoch + 1, members, count,
                                        faults};
    submit(VSR_REQUEST_RECONFIGURE, &next);
    g.group = next;
}

static void reconfigure(const struct vsr_member *members)
{
    change(members, 3, 1);
    UNTIL(settled());
    write_some(1);
}

static bool caught_up(uint64_t replica)
{
    return leader() != 0 &&
           status(replica).applied == status(leader()).committed;
}

static void start(uint64_t subject, uint32_t operations)
{
    const struct vsr_membership seed = {0, m123, 3, 1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    g.group = seed;
    g.subject = subject;
    g.run = 1;
    g.held = NOTHING;
    for (uint64_t i = 1; i <= NODES; i++) {
        struct vsr_options options = mem_options(i, &seed);
        if (i > 3) {
            options.start_mode = VSR_START_JOIN;
            options.join_role = VSR_MEMBER_FULL;
        }
        if (i == subject)
            options.limits.operations = operations;
        CHECK(options.retry_ns == RETRY);
        g.nodes[i] = mem_cluster_add(g.cluster, &options);
    }
    write_some(2);
    UNTIL(settled() && caught_up(4) && caught_up(5) && caught_up(6));
}

static void finish(void)
{
    mem_cluster_destroy(g.cluster);
}

static void restart(const struct vsr_membership *seed)
{
    mem_node_seed(g.nodes[g.subject], seed);
    CHECK(mem_node_restart(g.nodes[g.subject],
                           (struct vsr_id){g.subject, ++g.run}) == VSR_OK);
    g.asked = 0;
    advance(g.now);
}

/* The state that a restart would find. */
static uint32_t recorded(void)
{
    const struct mem_store *store = mem_node_store(g.nodes[g.subject]);
    const struct vsr_recovered *durable =
        mem_store_recovered(store, mem_store_durable(store));
    return durable == NULL ? 0 : durable->hard.state;
}

/* The subject goes down with this record of epoch 0. */
static void go_away(uint32_t record)
{
    const struct vsr_membership seed = {0, m123, 3, 1};
    if (record == VSR_HARD_RECOVERING) {
        mem_node_crash(g.nodes[g.subject]);
        mem_node_lose_disk(g.nodes[g.subject]);
        g.cut = bit(g.subject);
        restart(&seed);
    }
    g.cut = bit(g.subject);
    UNTIL(recorded() == record);
    mem_node_crash(g.nodes[g.subject]);
    g.cut = 0;
    CHECK(recorded() == record);
}

/* The subject comes back, perhaps first with the seed that it always had. */
static void come_back(uint32_t record)
{
    const struct vsr_membership seed = {0, m123, 3, 1};
    if (record != VSR_HARD_NORMAL) {
        restart(&seed);
        run(200);
        CHECK(status(g.subject).epoch == 0);
        mem_node_crash(g.nodes[g.subject]);
        CHECK(recorded() == record);
    }
    restart(&g.group);
}

/* It has found its group, and asks nobody any more. */
static void asks_no_more(void)
{
    CHECK(g.asked != 0);
    g.asked = 0;
    run(100);
    CHECK(g.asked == 0);
}

static void learner(bool stopped)
{
    start(6, 64);
    reconfigure(m123);
    CHECK(in(6, VSR_STATE_WARMING, 1, VSR_EPOCH_STEADY));
    mem_node_crash(g.nodes[6]);
    reconfigure(m456);
    for (uint64_t i = 1; i <= 3; i++)
        CHECK(status(i).state == VSR_STATE_RETIRED);

    if (stopped)
        mem_node_crash(g.nodes[4]);
    restart(&g.group);
    UNTIL(in(6, VSR_STATE_NORMAL, 2, VSR_EPOCH_STEADY) && caught_up(6));
    write_some(1);
    UNTIL(caught_up(6));
    asks_no_more();
    finish();
}

static void late(void)
{
    start(6, 64);
    g.cut = bit(6);
    change(m45, 2, 0);
    UNTIL(settled());
    write_some(1);
    for (uint64_t i = 1; i <= 3; i++)
        CHECK(status(i).state == VSR_STATE_RETIRED);
    g.cut = 0;
    run(20 * RETRY);
    CHECK(in(6, VSR_STATE_WARMING, 0, VSR_EPOCH_STEADY));

    change(m456, 3, 1);
    UNTIL(in(4, VSR_STATE_NORMAL, 2, VSR_EPOCH_STEADY) &&
          in(5, VSR_STATE_NORMAL, 2, VSR_EPOCH_STEADY));
    write_some(1);
    run(20 * RETRY);
    CHECK(in(6, VSR_STATE_WARMING, 0, VSR_EPOCH_STEADY));

    mem_node_crash(g.nodes[6]);
    restart(&g.group);
    UNTIL(in(6, VSR_STATE_NORMAL, 2, VSR_EPOCH_STEADY) && caught_up(6));
    write_some(1);
    UNTIL(caught_up(6));
    asks_no_more();
    finish();
}

static void replaced(uint32_t record)
{
    start(3, 64);
    go_away(record);
    reconfigure(m234);
    reconfigure(m345);
    for (uint64_t i = 1; i <= 2; i++)
        CHECK(status(i).state == VSR_STATE_RETIRED);

    come_back(record);
    UNTIL(in(3, VSR_STATE_NORMAL, 2, VSR_EPOCH_STEADY) && caught_up(3));
    asks_no_more();
    finish();
}

static void left_out(uint32_t record)
{
    start(3, 64);
    go_away(record);
    reconfigure(m124);
    reconfigure(m456);
    for (uint64_t i = 1; i <= 2; i++)
        CHECK(status(i).state == VSR_STATE_RETIRED);

    come_back(record);
    UNTIL(status(3).state == VSR_STATE_RETIRED);
    CHECK(in(3, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING));
    asks_no_more();

    const struct vsr_membership newer = {3, m456, 3, 1};
    mem_node_crash(g.nodes[3]);
    restart(&newer);
    run(100);
    CHECK(in(3, VSR_STATE_RETIRED, 2, VSR_EPOCH_TRANSFERRING) && g.asked == 0);
    finish();
}

static void old_seed(void)
{
    const struct vsr_membership older = {0, m234, 3, 1};
    const struct vsr_membership same = {1, m234, 3, 1};
    const struct vsr_membership *seeds[] = {&older, &same};
    start(3, 64);
    reconfigure(m123);
    for (uint32_t i = 0; i < 2; i++) {
        mem_node_crash(g.nodes[3]);
        g.cut = bit(3);
        restart(seeds[i]);
        run(200);
        CHECK(status(3).state == VSR_STATE_VIEW_CHANGE && g.asked == 0);
    }
    finish();
}

static void beside(void)
{
    const struct vsr_membership early = {1, m456, 3, 1};
    start(6, 64);
    mem_node_crash(g.nodes[6]);
    write_some(3);
    restart(&early);
    for (uint32_t i = 0; i < 5; i++) {
        UNTIL(caught_up(6));
        write_some(3);
    }
    CHECK(in(6, VSR_STATE_WARMING, 0, VSR_EPOCH_STEADY));
    CHECK(g.asked != 0);
    finish();
}

/* Replication reports its own retries in any state, and the first of those starts
 * with the first question. Without a free operation the second question is late,
 * so from then on its deadlines are between theirs. */
static void paced(void)
{
    const struct vsr_membership newer = {2, m345, 3, 1};
    start(3, 1);
    mem_node_crash(g.nodes[3]);
    g.cut = bit(3);
    g.held = VSR_OP_SEND;
    restart(&newer);
    run(RETRY + 2);
    g.held = NOTHING;
    pump();
    const uint64_t second = g.now;
    CHECK(g.asked == 2);
    while (g.asked < 8) {
        CHECK(status(3).state == VSR_STATE_NORMAL);
        CHECK(g.at == second + (uint64_t)(g.asked - 2) * RETRY);
        CHECK(g.last == 5 - g.asked % 2);
        const uint64_t next = mem_node_event(g.nodes[3], NULL).deadline;
        CHECK(next > g.now && next <= g.at + RETRY);
        advance(next);
    }
    finish();
}

static bool waits(uint32_t type)
{
    for (size_t j = 0; j < mem_node_effects(g.nodes[g.subject]); j++)
        if (mem_node_effect(g.nodes[g.subject], j)->type == type)
            return true;
    return false;
}

static void held(uint32_t type)
{
    const struct vsr_membership newer = {2, m345, 3, 1};
    start(3, type == VSR_OP_SEND ? 1 : 64);
    mem_node_crash(g.nodes[3]);
    g.cut = bit(3);
    if (type == VSR_OP_SNAPSHOT_INSTALL)
        g.held = type;
    restart(&newer);
    CHECK(g.asked == (type == VSR_OP_SNAPSHOT_INSTALL ? 0 : 1));

    g.held = type;
    if (type == VSR_OP_STORE)
        UNTIL(status(3).state == VSR_STATE_VIEW_CHANGE);
    else
        run(RETRY);
    CHECK(waits(type));
    const uint32_t asked = g.asked;
    run(4 * RETRY);
    CHECK(g.asked == asked);
    g.held = NOTHING;
    pump();
    CHECK(g.asked > asked);
    finish();
}

int main(void)
{
    static const uint32_t records[] = {VSR_HARD_NORMAL, VSR_HARD_VIEW_CHANGE,
                                       VSR_HARD_RECOVERING};
    learner(false);
    learner(true);
    late();
    for (uint32_t i = 0; i < 3; i++) {
        replaced(records[i]);
        left_out(records[i]);
    }
    old_seed();
    beside();
    paced();
    held(VSR_OP_SEND);
    held(VSR_OP_STORE);
    held(VSR_OP_SNAPSHOT_INSTALL);
    return 0;
}
