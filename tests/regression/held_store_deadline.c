#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>

/* A round that waits for its hard state reports no past deadline.
 *
 * docs/vsr-api.md "Driving the core": "A deadline at or before the last TIME
 * comes only with MORE or an event error, so a host that sleeps until the
 * deadline does not spin while an operation is outstanding." Each kind of
 * round (a recovery, a view change, a catch-up, an epoch discovery and a
 * warm-up) first stores its hard state and sends nothing until that is safe.
 *
 * Origin: tests/integration/engine over real engines. A replica RECOVERING
 * from a lost store reported its round's retry time, which had passed, for as
 * long as the I/O layer's store held its hard-state STORE to create the log
 * (decisions/recover-missing-log), and the engine polled it in a loop.
 *
 * One replica stands alone; the test writes the messages that start its round
 * and reads the ones it sends. It holds the round's STORE while TIME goes one
 * by one, then completes it: the timers that expired meanwhile are acted on
 * there and then (decisions/deadline-means-work). The round sends its first
 * request, or, once its election timer has expired, enters the next view. A
 * view round has no election timer until a quorum, itself among them, has
 * called for its view, and its own call counts only once its hard state is
 * safe (decisions/view-called-by-quorum): it stays in its view. */

enum { VIEW_TIMEOUT = 50, SHORT = 40, LONG = 2 * VIEW_TIMEOUT + 10 };

enum kind { RECOVERY, VIEW, CATCHUP, EPOCH, WARMUP };

struct round {
    const char *name;
    enum kind kind;
    uint32_t state;   /* The round's state; its STOREs are held in it. */
    uint32_t request; /* The type of its first request. */
    uint64_t held;    /* The last TIME with its STORE held. */
    uint64_t view;    /* The view once the STORE has completed. */
};

struct host {
    struct mem_cluster *cluster;
    struct mem_node *node;
    uint32_t held_state; /* STOREs stay outstanding in this state. */
    uint32_t request;
    size_t requests; /* SENDs of that type. */
};

static const struct vsr_member members[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership seed = {0, members, 3, 1};

static struct vsr_status status(struct host *h)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(h->node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool is_store(struct host *h, size_t index)
{
    return mem_node_effect(h->node, index)->type == VSR_OP_STORE;
}

static bool holds_store(struct host *h)
{
    for (size_t i = 0; i < mem_node_effects(h->node); i++) {
        if (is_store(h, i))
            return true;
    }
    return false;
}

static bool completes(struct host *h, size_t index)
{
    if (is_store(h, index) && status(h).state == h->held_state)
        return false;
    return mem_node_complete(h->node, index, VSR_IO_OK);
}

/* Complete every effect but the held STOREs until the replica idles. The
 * messages it sends are counted and lost. */
static void settle(struct host *h)
{
    for (size_t turn = 0; turn < 10000; turn++) {
        const struct mem_step step = mem_node_event(h->node, NULL);
        bool progress =
            step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        for (size_t i = 0; i < mem_node_effects(h->node) && !progress; i++)
            progress = completes(h, i);
        while (mem_cluster_messages(h->cluster) != 0) {
            if (mem_cluster_message(h->cluster, 0, NULL)->type == h->request)
                h->requests++;
            mem_cluster_drop(h->cluster, 0);
        }
        if (!progress)
            return;
    }
    CHECK(false);
}

static void receive(struct host *h, const struct vsr_message *message)
{
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, message, 1};
    CHECK(mem_node_event(h->node, &event).consumed == 1);
}

/* What starts the round on a NORMAL backup: a member that left for view 1, a
 * commitment past the backup's log, or an epoch whose boundary is. */
static void start(struct host *h, enum kind kind)
{
    const struct vsr_membership next = {1, members, 3, 1};
    const struct vsr_epoch epoch = {&next, &seed, 5, VSR_EPOCH_STEADY, 0};
    const struct vsr_nonce call = {{3, 1}, 1};
    const struct vsr_message change = {
        {1, 1}, 0, 1, 3, VSR_MSG_START_VIEW_CHANGE, 0, 0, &call};
    const struct vsr_message commit = {{1, 1},         0, 0, 1,
                                       VSR_MSG_COMMIT, 0, 5, NULL};
    const struct vsr_message announce = {{1, 1}, 1, 0,     1, VSR_MSG_NEW_EPOCH,
                                         0,      5, &epoch};
    switch (kind) {
    case VIEW:
        receive(h, &change);
        break;
    case CATCHUP:
        receive(h, &commit);
        break;
    case EPOCH:
        receive(h, &announce);
        break;
    case RECOVERY:
    case WARMUP:
    default:
        CHECK(false);
    }
}

static void hold(const struct round *round)
{
    struct host h = {.cluster = mem_cluster_create(),
                     .held_state = UINT32_MAX,
                     .request = round->request};
    const bool boot = round->kind == RECOVERY || round->kind == WARMUP;
    struct vsr_options options =
        mem_options(round->kind == WARMUP ? 4 : 2, &seed);
    uint64_t now = 0;

    fprintf(stderr, "held_store_deadline: %s\n", round->name);
    CHECK(options.view_timeout_ns == VIEW_TIMEOUT);
    if (round->kind == RECOVERY)
        options.start_mode = VSR_START_RECOVER;
    if (round->kind == WARMUP) {
        options.start_mode = VSR_START_JOIN;
        options.join_role = VSR_MEMBER_FULL;
    }
    h.node = mem_cluster_add(h.cluster, &options);
    if (boot)
        h.held_state = round->state;
    CHECK(mem_node_time(h.node, now).consumed == 1);
    settle(&h);
    if (!boot) {
        CHECK(status(&h).state == VSR_STATE_NORMAL);
        h.held_state = round->state;
        start(&h, round->kind);
        settle(&h);
    }
    while (now < round->held) {
        const struct mem_step step = mem_node_time(h.node, ++now);
        CHECK(step.result == VSR_OK && step.consumed == 1);
        CHECK(step.deadline > now);
        /* Only the heartbeat is left to a round that waits for its store. */
        if (round->kind == RECOVERY && now == 7)
            CHECK(step.deadline == 10);
        settle(&h);
        CHECK(status(&h).state == round->state);
        CHECK(holds_store(&h) && h.requests == 0);
    }
    h.held_state = UINT32_MAX;
    settle(&h);
    CHECK(status(&h).view == round->view);
    CHECK(h.requests != 0);
    mem_cluster_destroy(h.cluster);
}

int main(int argc, char **argv)
{
    /* A catch-up's own election timer acts while the STORE is held, so a long
     * one ends as a view round, which only the replica itself calls for. */
    static const struct round rounds[] = {
        {"recovery", RECOVERY, VSR_STATE_RECOVERING, VSR_MSG_RECOVERY, LONG, 0},
        {"view", VIEW, VSR_STATE_VIEW_CHANGE, VSR_MSG_START_VIEW_CHANGE, LONG,
         1},
        {"catch-up", CATCHUP, VSR_STATE_VIEW_CHANGE, VSR_MSG_GET_STATE, SHORT,
         0},
        {"catch-up, then view", CATCHUP, VSR_STATE_VIEW_CHANGE,
         VSR_MSG_START_VIEW_CHANGE, LONG, 1},
        {"epoch", EPOCH, VSR_STATE_TRANSITIONING, VSR_MSG_GET_STATE, LONG, 0},
        {"warm-up", WARMUP, VSR_STATE_WARMING, VSR_MSG_GET_STATE, LONG, 0}};

    (void)argv;
    CHECK(argc == 1);
    for (size_t i = 0; i < sizeof(rounds) / sizeof(rounds[0]); i++)
        hold(&rounds[i]);
    return 0;
}
