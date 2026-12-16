#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

/* Regression for a primary that stopped applying, and so replying, for good
 * while one member was dead, found by tests/integration/engine over real
 * engines.
 *
 * The primary announced, and so applied, nothing until every other member had
 * been sent the whole commitment. A member more than batch_entries behind is
 * only ever sent batches whose `committed` stops at the batch's end, and a
 * failed SEND or the retransmission timer rewinds it to what it acknowledged,
 * so a dead one was sent the same batch again and again: request
 * batch_entries + 1 committed and was never applied.
 *
 * Only the RECONFIGURE that ends the epoch waits for the other members now
 * (docs/design/decisions/boundary-final-commit.md), and for a member whose
 * SEND stays outstanding no longer than retry_ns. The cases kill a backup, kill
 * the old primary, and replace a dead member by RECONFIGURE, with its SENDs
 * ending RETRY and with them never ending. The memory cluster completes every
 * SEND OK at once, so the test withholds the completion of those to the dead
 * member itself. */

enum { MEMBERS = 3, NODES = 4, LEARNER = 4, REQUESTS = 24, RETRY = 5 };

static const struct vsr_member members[MEMBERS] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership membership = {0, members, MEMBERS, 1};
static const struct vsr_span span = {"dead", 4};
static const struct vsr_blob body = {&span, 4, 1, 0};

struct group {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES]; /* nodes[id - 1]; NULL before it joins */
    uint64_t now;
    uint64_t number; /* of the last request */
    uint64_t dead;   /* the crashed member, or 0 */
    bool silent;     /* SENDs to the dead member never complete */
    uint64_t alone;  /* member whose epoch announcements are late, or 0 */
    bool voteless;   /* PREPARE_OKs are late */
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;

    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool alive(const struct group *group, size_t i)
{
    return group->nodes[i] != NULL && mem_node_alive(group->nodes[i]);
}

static bool to_dead(const struct group *group, const struct vsr_op *op)
{
    return op->type == VSR_OP_SEND && group->dead != 0 &&
           op->arg == group->dead;
}

/* Completes every outstanding SEND to the dead member with RETRY, as the
 * engine does retry_ns after it failed (decisions/step-loop): called when
 * time advances, never within a drive, where the core would send again at
 * once. */
static void fail_dead_sends(struct group *group)
{
    for (size_t i = 0; i < NODES; i++) {
        uint64_t ids[64];
        size_t count = 0;

        if (!alive(group, i))
            continue;
        struct mem_node *node = group->nodes[i];
        /* Only those outstanding now: each RETRY makes the core send
         * again at once, and those wait for the next time step. */
        for (size_t j = 0; j < mem_node_effects(node) && count < 64; j++)
            if (to_dead(group, mem_node_effect(node, j)))
                ids[count++] = mem_node_effect(node, j)->id;
        for (size_t k = 0; k < count; k++) {
            for (size_t j = 0; j < mem_node_effects(node); j++) {
                if (mem_node_effect(node, j)->id == ids[k]) {
                    (void)mem_node_complete(node, j, VSR_IO_RETRY);
                    break;
                }
            }
        }
    }
}

/* A live backup that heard the final commit enters the new epoch first, and
 * its START_EPOCH takes the primary along at once, before the wait under test
 * ends. These messages stay queued while the primary must get there alone, and
 * PREPARE_OKs while the boundary must not commit yet. */
static bool late(const struct group *group, const struct vsr_message *message,
                 uint64_t to)
{
    if (group->voteless && message->type == VSR_MSG_PREPARE_OK)
        return true;
    return group->alone != 0 && to == group->alone &&
           (message->type == VSR_MSG_START_EPOCH ||
            message->type == VSR_MSG_NEW_EPOCH);
}

/* Steps every live node, completes its effects (OK, but SENDs to the dead
 * member stay outstanding), delivers messages except to the dead one. */
static void drive(struct group *group)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;

        for (size_t i = 0; i < NODES; i++) {
            if (!alive(group, i))
                continue;
            struct mem_node *node = group->nodes[i];
            const struct mem_step step = mem_node_event(node, NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(node); j++) {
                if (to_dead(group, mem_node_effect(node, j)))
                    continue;
                if (mem_node_complete(node, j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(group->cluster); i++) {
            uint64_t to;

            const struct vsr_message *message =
                mem_cluster_message(group->cluster, i, &to);
            if (group->dead != 0 && to == group->dead) {
                mem_cluster_drop(group->cluster, i);
                progress = true;
                break;
            }
            if (late(group, message, to))
                continue;
            if (mem_cluster_deliver(group->cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(group->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(struct group *group)
{
    for (size_t i = 0; i < NODES; i++) {
        if (!alive(group, i))
            continue;
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 10000);
            const struct mem_step step =
                mem_node_time(group->nodes[i], group->now);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.consumed == 1)
                break;
        }
    }
}

/* Advances time by one and lets the group act on it. */
static void pass(struct group *group)
{
    group->now += 1;
    tick(group);
    if (!group->silent)
        fail_dead_sends(group);
    drive(group);
}

static struct mem_node *leader(struct group *group)
{
    for (size_t i = 0; i < NODES; i++)
        if (alive(group, i) &&
            status(group->nodes[i]).state == VSR_STATE_NORMAL &&
            status(group->nodes[i]).primary == mem_node_id(group->nodes[i]))
            return group->nodes[i];
    return NULL;
}

static bool replied(struct mem_node *node, uint64_t route)
{
    for (size_t i = mem_node_replies(node); i > 0; i--) {
        uint64_t found;
        const struct vsr_reply *answer = mem_node_reply(node, i - 1, &found);

        if (found == route && answer->status == VSR_REPLY_OK)
            return true;
    }
    return false;
}

static void submit(struct mem_node *node, uint64_t number, uint64_t epoch,
                   uint32_t type, const void *data)
{
    const struct vsr_request request = {
        {{330, 1}, number}, epoch, type, 0, data};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, number, &request, 1};
    const struct mem_step step = mem_node_event(node, &event);

    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
}

/* Submits the next command at the primary, whoever it is by then, until it is
 * answered OK. */
static void command(struct group *group, uint64_t epoch)
{
    const uint64_t number = ++group->number;

    for (unsigned round = 0; round < 256; round++) {
        struct mem_node *primary = leader(group);

        if (primary != NULL && round % 16 == 0)
            submit(primary, number, epoch, VSR_REQUEST_COMMAND, &body);
        drive(group);
        if (primary != NULL && replied(primary, number))
            return;
        pass(group);
    }
    struct mem_node *primary = leader(group);

    if (primary != NULL)
        fprintf(stderr,
                "request %" PRIu64 " not replied: committed %" PRIu64
                " applied %" PRIu64 "\n",
                number, status(primary).committed, status(primary).applied);
    CHECK(false);
}

/* Under a settled primary, each command is answered without waiting for time
 * to pass, whatever the SENDs to the dead member do: they end RETRY, unless
 * the group is silent, between the commands. */
static void commands(struct group *group, uint64_t epoch, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        const uint64_t before = group->now;

        command(group, epoch);
        CHECK(group->now == before);
        pass(group);
    }
}

static void start(struct group *group, bool silent)
{
    *group = (struct group){.cluster = mem_cluster_create(), .silent = silent};
    for (uint32_t i = 0; i < MEMBERS; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);

        CHECK(options.limits.batch_entries < REQUESTS);
        CHECK(options.retry_ns == RETRY);
        group->nodes[i] = mem_cluster_add(group->cluster, &options);
    }
    tick(group);
    drive(group);
}

static void crash(struct group *group, uint64_t id)
{
    mem_node_crash(group->nodes[id - 1]);
    group->dead = id;
}

/* The dead member is gone from the start, so it falls more than a batch
 * behind. */
static void dead_backup(void)
{
    struct group group;

    start(&group, false);
    crash(&group, 3);
    commands(&group, 0, REQUESTS);
    mem_cluster_destroy(group.cluster);
}

static void dead_old_primary(void)
{
    struct group group;

    start(&group, false);
    command(&group, 0);
    CHECK(leader(&group) == group.nodes[0]);
    crash(&group, 1);
    while (leader(&group) == NULL) {
        CHECK(group.now < 1024);
        pass(&group);
    }
    commands(&group, 0, REQUESTS);
    CHECK(leader(&group) != NULL && status(leader(&group)).view != 0);
    mem_cluster_destroy(group.cluster);
}

static void join(struct group *group)
{
    struct vsr_options options = mem_options(LEARNER, &membership);

    options.start_mode = VSR_START_JOIN;
    options.join_role = VSR_MEMBER_FULL;
    group->nodes[LEARNER - 1] = mem_cluster_add(group->cluster, &options);
    tick(group);
    for (unsigned round = 0; round < 1024; round++) {
        const struct vsr_status learner = status(group->nodes[LEARNER - 1]);

        if (learner.state == VSR_STATE_WARMING &&
            learner.applied >= status(group->nodes[0]).committed)
            return;
        pass(group);
    }
    CHECK(false);
}

static bool steady(struct group *group, uint64_t id)
{
    const struct vsr_status current = status(group->nodes[id - 1]);

    return current.epoch == 1 && current.state == VSR_STATE_NORMAL &&
           current.configuration->phase == VSR_EPOCH_STEADY;
}

static bool sending_to_dead(const struct group *group, struct mem_node *node)
{
    for (size_t j = 0; j < mem_node_effects(node); j++)
        if (to_dead(group, mem_node_effect(node, j)))
            return true;
    return false;
}

/* Replaces dead member 3 by learner 4. From when the boundary is committed,
 * the primary waits for the SEND outstanding to member 3. One that ends RETRY
 * lets it issue a plain COMMIT, which is enough. One that never ends is given
 * up retry_ns later: the primary reports no later deadline while it waits, so
 * a host that sleeps until then brings the TIME that ends the wait
 * (docs/design/decisions/deadline-means-work.md). */
static void replace_dead_member(bool silent)
{
    const struct vsr_member replacement[MEMBERS] = {{1, VSR_MEMBER_FULL, 0},
                                                    {2, VSR_MEMBER_FULL, 0},
                                                    {4, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {1, replacement, MEMBERS, 1};
    struct group group;

    start(&group, silent);
    crash(&group, 3);
    commands(&group, 0, REQUESTS);
    join(&group);
    /* The dead member's retry runs on multiples of RETRY and the live one's
     * from the PREPARE of the boundary, so a commit later than that PREPARE and
     * off those multiples ends the wait at a time that neither reports. */
    while (group.now % RETRY != 1)
        pass(&group);

    struct mem_node *primary = group.nodes[0];
    const uint64_t boundary = status(primary).committed + 1;
    const uint64_t number = ++group.number;

    CHECK(leader(&group) == primary);
    group.alone = mem_node_id(primary);
    group.voteless = true;
    submit(primary, number, 0, VSR_REQUEST_RECONFIGURE, &next);
    drive(&group);
    pass(&group);
    CHECK(status(primary).committed < boundary);
    group.voteless = false;
    drive(&group);
    for (unsigned round = 0; status(primary).committed < boundary; round++) {
        CHECK(round < 64);
        pass(&group);
    }

    const uint64_t committed_at = group.now;

    CHECK(status(primary).committed == boundary);
    CHECK(status(primary).epoch == 0);
    CHECK(sending_to_dead(&group, primary));
    /* The wait is for the dead member only: the live backup has already been
     * issued the final commit. */
    CHECK(status(group.nodes[1]).committed == boundary);
    while (status(primary).epoch == 0) {
        CHECK(group.now < committed_at + RETRY);
        if (silent)
            CHECK(mem_node_event(primary, NULL).deadline <=
                  committed_at + RETRY);
        pass(&group);
    }
    if (silent)
        CHECK(group.now == committed_at + RETRY);
    else
        CHECK(group.now < committed_at + RETRY);
    group.alone = 0;

    for (unsigned round = 0; !replied(primary, number) || !steady(&group, 1) ||
                             !steady(&group, 2) || !steady(&group, 4);
         round++) {
        CHECK(round < 1024);
        pass(&group);
    }
    command(&group, 1);
    CHECK(!alive(&group, 2));
    mem_cluster_destroy(group.cluster);
}

int main(int argc, char **argv)
{
    (void)argv;
    CHECK(argc == 1);
    dead_backup();
    dead_old_primary();
    replace_dead_member(false);
    replace_dead_member(true);
    return 0;
}
