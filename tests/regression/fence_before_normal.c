#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* A member that has learned a later epoch, and waits for the fence of its old
 * one to be stored, must not enter NORMAL in the old epoch meanwhile
 * (docs/design/core/epochs.md invariant 3).
 *
 * Found by `tests/fuzzy/cluster 605 1 600 quiet 160`, which failed H6 and
 * has since stopped reaching this schedule: a view change stored its NORMAL
 * record, the member learned the next epoch and issued the fence's
 * RECOVERING record, and the view change then entered NORMAL. From epoch 1
 * on that also forgot the waiting descriptor, so the member sent START_VIEW
 * over a stored RECOVERING and never left the epoch.
 *
 * Three full members are STEADY in an epoch. Member 1 commits the next epoch's
 * boundary with member 3's acknowledgment and tells nobody. Member 2 has a
 * round whose NORMAL record is stored but not yet completed when member 1's
 * START_EPOCH reaches it. The NORMAL record then completes, and the STORE of
 * the fence is held.
 *
 * - view: the round is a view change that member 2 leads.
 * - recovery: the round is a quorum recovery in the old epoch, after a restart
 *   under replicated durability.
 *
 * Each runs from epoch 0 and from epoch 1. Member 2 then follows one more
 * epoch, which it learns from START_EPOCH alone, and drops a replaced
 * checkpoint, so no descriptor and no checkpoint guard was left behind. */

enum { NODES = 3, OLD = 0, MEMBER = 1, OTHER = 2 };
#define NO_STATE UINT32_MAX /* No hard state: VSR_HARD_NORMAL is 0. */
enum round { VIEW, RECOVERY };
enum traffic {
    OPEN,     /* Everything is delivered. */
    SECRET,   /* Of member 1's messages, only PREPARE to member 3. */
    ANNOUNCE, /* And START_EPOCH to member 2. */
    DEAF      /* Everything but PREPARE and COMMIT to member 2. */
};

struct schedule {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint64_t commands;
    uint64_t epoch; /* The old epoch. */
    enum traffic traffic;
    uint32_t hold; /* Member 2's STORE of this hard state stays outstanding. */
    bool waiting;  /* Member 2 has learned the next epoch. */
    uint32_t drops;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

/* The state in the hard state that an effect stores, or NO_STATE. */
static uint32_t stored_state(const struct vsr_op *op)
{
    if (op->type != VSR_OP_STORE)
        return NO_STATE;
    const struct vsr_store *store = op->data;
    for (uint32_t i = 0; i < store->count; i++)
        if (store->changes[i].type == VSR_STORE_HARD_STATE)
            return ((const struct vsr_hard_state *)store->changes[i].data)
                ->state;
    return NO_STATE;
}

static bool storing(const struct schedule *s, uint32_t state)
{
    for (size_t i = 0; i < mem_node_effects(s->nodes[MEMBER]); i++)
        if (stored_state(mem_node_effect(s->nodes[MEMBER], i)) == state)
            return true;
    return false;
}

static bool allowed(const struct schedule *s, const struct vsr_message *message,
                    uint64_t to)
{
    const bool log =
        message->type == VSR_MSG_PREPARE || message->type == VSR_MSG_COMMIT;
    if (s->traffic == OPEN)
        return true;
    if (s->traffic == DEAF)
        return to != MEMBER + 1 || !log;
    if (message->from != OLD + 1)
        return true;
    if (message->type == VSR_MSG_PREPARE)
        return to == OTHER + 1;
    return s->traffic == ANNOUNCE && to == MEMBER + 1 &&
           message->type == VSR_MSG_START_EPOCH;
}

/* What must hold at every step from the START_EPOCH on. */
static void watch(const struct schedule *s)
{
    const struct vsr_status member = status(s->nodes[MEMBER]);
    if (s->waiting)
        CHECK(member.state != VSR_STATE_NORMAL || member.epoch != s->epoch);
    for (size_t i = 0; s->waiting && i < mem_cluster_messages(s->cluster); i++)
        CHECK(mem_cluster_message(s->cluster, i, NULL)->from != MEMBER + 1 ||
              mem_cluster_message(s->cluster, i, NULL)->type !=
                  VSR_MSG_START_VIEW);
}

static void drive(struct schedule *s)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (size_t i = 0; i < NODES; i++) {
            const struct mem_step step = mem_node_event(s->nodes[i], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            watch(s);
            for (size_t j = 0; j < mem_node_effects(s->nodes[i]); j++) {
                const struct vsr_op *op = mem_node_effect(s->nodes[i], j);
                const bool drop =
                    i == MEMBER && op->type == VSR_OP_SNAPSHOT_DROP;
                if (i == MEMBER && s->hold != NO_STATE &&
                    stored_state(op) == s->hold)
                    continue;
                if (mem_node_complete(s->nodes[i], j, VSR_IO_OK)) {
                    s->drops += drop;
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(s->cluster); i++) {
            uint64_t to;
            const struct vsr_message *message =
                mem_cluster_message(s->cluster, i, &to);
            if (!allowed(s, message, to)) {
                mem_cluster_drop(s->cluster, i);
                progress = true;
                break;
            }
            if (mem_cluster_deliver(s->cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(s->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick_node(struct schedule *s, uint32_t node)
{
    /* Pending output may consume the work quantum before TIME admission. */
    unsigned attempt;
    for (attempt = 0; attempt < 10000; attempt++) {
        const struct mem_step step = mem_node_time(s->nodes[node], s->now);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        if (step.consumed == 1)
            break;
    }
    CHECK(attempt < 10000);
}

static bool settled(const struct schedule *s, uint64_t epoch)
{
    const struct vsr_status first = status(s->nodes[OLD]);
    for (size_t i = 0; i < NODES; i++) {
        const struct vsr_status current = status(s->nodes[i]);
        if (current.state != VSR_STATE_NORMAL || current.epoch != epoch ||
            current.configuration->phase != VSR_EPOCH_STEADY ||
            current.view != first.view || current.applied != first.committed ||
            current.committed != first.committed)
            return false;
    }
    return true;
}

/* Advances time in heartbeat steps until every member is NORMAL and STEADY in
 * the epoch, in one view, and has applied the same commitment. */
static void settle(struct schedule *s, uint64_t epoch)
{
    for (unsigned round = 0; round < 256; round++) {
        drive(s);
        if (settled(s, epoch))
            return;
        s->now += 10;
        for (uint32_t i = 0; i < NODES; i++)
            tick_node(s, i);
    }
    CHECK(false);
}

static void submit(struct schedule *s, const struct vsr_request *request)
{
    const uint64_t primary = status(s->nodes[OLD]).primary;
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, 1, request, 1};
    const struct mem_step step = mem_node_event(s->nodes[primary - 1], &event);
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    CHECK(step.consumed == 1);
}

static const struct vsr_member members[NODES] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};

static void reconfigure(struct schedule *s, uint64_t epoch)
{
    const struct vsr_membership next = {epoch, members, NODES, 1};
    const struct vsr_request request = {
        {{7, epoch}, 1}, epoch - 1, VSR_REQUEST_RECONFIGURE, 0, &next};
    submit(s, &request);
}

static void command(struct schedule *s, uint64_t epoch)
{
    const struct vsr_span span = {"fence", 5};
    const struct vsr_blob body = {&span, 5, 1, 0};
    const struct vsr_request request = {
        {{8, 1}, ++s->commands}, epoch, VSR_REQUEST_COMMAND, 0, &body};
    const uint64_t committed = status(s->nodes[OLD]).committed;
    submit(s, &request);
    settle(s, epoch);
    CHECK(status(s->nodes[MEMBER]).applied == committed + 1);
}

/* Commits the next epoch's boundary at member 1, which alone knows it. */
static void leave(struct schedule *s)
{
    s->traffic = SECRET;
    reconfigure(s, s->epoch + 1);
    drive(s);
    CHECK(status(s->nodes[OLD]).epoch == s->epoch + 1);
    CHECK(status(s->nodes[MEMBER]).epoch == s->epoch);
    CHECK(status(s->nodes[OTHER]).epoch == s->epoch);
}

static void start_view_change(struct schedule *s)
{
    leave(s);
    s->hold = VSR_HARD_NORMAL;
    s->now += 60;
    tick_node(s, MEMBER);
    tick_node(s, OTHER);
    drive(s);
    CHECK(status(s->nodes[MEMBER]).state == VSR_STATE_VIEW_CHANGE);
    CHECK(status(s->nodes[MEMBER]).primary == MEMBER + 1);
}

static void start_recovery(struct schedule *s)
{
    mem_node_flush(s->nodes[MEMBER]);
    mem_node_crash(s->nodes[MEMBER]);
    CHECK(mem_node_restart(s->nodes[MEMBER], (struct vsr_id){2, 2}) == VSR_OK);
    tick_node(s, MEMBER);
    s->hold = VSR_HARD_NORMAL;
    drive(s);
    CHECK(status(s->nodes[MEMBER]).state == VSR_STATE_RECOVERING);
    leave(s);
}

static void run(enum round round, uint64_t epoch)
{
    const struct vsr_membership membership = {0, members, NODES, 1};
    struct schedule s = {
        .cluster = mem_cluster_create(), .epoch = epoch, .hold = NO_STATE};
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);
        if (round == RECOVERY)
            options.durability = VSR_REPLICATED;
        s.nodes[i] = mem_cluster_add(s.cluster, &options);
        tick_node(&s, i);
    }
    settle(&s, 0);
    if (epoch == 1) {
        reconfigure(&s, 1);
        settle(&s, 1);
    }
    command(&s, epoch);

    if (round == VIEW)
        start_view_change(&s);
    else
        start_recovery(&s);
    CHECK(storing(&s, VSR_HARD_NORMAL));

    /* Member 1 announces the epoch again, now to member 2. */
    s.traffic = ANNOUNCE;
    s.now += 10;
    tick_node(&s, OLD);
    s.waiting = true;
    drive(&s);
    CHECK(status(s.nodes[MEMBER]).state == VSR_STATE_RECOVERING);
    CHECK(status(s.nodes[MEMBER]).epoch == epoch);
    CHECK(storing(&s, VSR_HARD_NORMAL));

    /* The round's record completes; the fence's STORE is issued and held. */
    s.hold = VSR_HARD_RECOVERING;
    drive(&s);
    CHECK(storing(&s, VSR_HARD_RECOVERING));
    CHECK(!storing(&s, VSR_HARD_NORMAL));
    CHECK(status(s.nodes[MEMBER]).state == VSR_STATE_RECOVERING);
    CHECK(status(s.nodes[MEMBER]).epoch == epoch);

    /* The fence is stored: member 2 takes the descriptor that waited. */
    s.hold = NO_STATE;
    drive(&s);
    CHECK(status(s.nodes[MEMBER]).epoch == epoch + 1);
    s.traffic = OPEN;
    settle(&s, epoch + 1);
    command(&s, epoch + 1);

    /* It learns one more epoch, again from START_EPOCH alone. */
    s.waiting = false;
    s.traffic = DEAF;
    reconfigure(&s, epoch + 2);
    settle(&s, epoch + 2);
    s.traffic = OPEN;

    /* Nothing holds the guard: a replaced checkpoint's image is dropped. */
    s.drops = 0;
    for (unsigned i = 0; i < 2; i++) {
        const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
        command(&s, epoch + 2);
        CHECK(mem_node_event(s.nodes[MEMBER], &hint).consumed == 1);
        drive(&s);
    }
    CHECK(s.drops != 0);
    mem_cluster_destroy(s.cluster);
}

int main(int argc, char **argv)
{
    (void)argv;
    CHECK(argc == 1);
    run(VIEW, 1);
    run(VIEW, 0);
    run(RECOVERY, 1);
    run(RECOVERY, 0);
    return 0;
}
