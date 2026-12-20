#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* One operation of the lagging replica that its host leaves outstanding. */
enum held {
    HOLD_NOTHING,
    HOLD_FENCE, /* The STORE of the hard state a discovery waits for. */
    HOLD_FETCH,
    HOLD_INSTALL,
    HOLD_CHUNK, /* The STORE of a fetched chunk. */
    HOLD_APPLY
};

struct group {
    struct mem_cluster *cluster;
    struct mem_node *nodes[5];
    uint32_t count;
    uint32_t fetches;  /* GET_LOG and range GET_STATE messages delivered. */
    uint64_t lagging;  /* The replica LAG and the schedules after it slow. */
    uint32_t answers;  /* Offers and chunks delivered to it. */
    enum held held;    /* Applies under every schedule, as does: */
    bool gap;          /* PREPAREs to the lagging replica are lost. */
    bool mark_partial; /* Mark discovery/recovery offers to lagging partial. */
    unsigned partial_offers;
    unsigned syncs;
};

enum schedule {
    FAIR,
    NO_ACKS,
    GAP,
    ONE_COPY,
    HOLD_LOG,
    LAG,
    PACED,    /* The lagging replica receives one offer or chunk a drive. */
    UNSERVED, /* Its fetches, and any answer on its way, are lost. */
    LATE,     /* The new primary's START_VIEW and heartbeats to it wait. */
    ALONE     /* Everything sent to it is lost. */
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static struct mem_node *lagging(const struct group *group)
{
    return group->nodes[group->lagging - 1];
}

static bool is_held(const struct group *group, const struct vsr_op *operation)
{
    if (operation->type == VSR_OP_STORE) {
        const struct vsr_store *store = operation->data;
        for (uint32_t i = 0; i < store->count; i++) {
            const struct vsr_change *change = &store->changes[i];
            if (group->held == HOLD_CHUNK && change->type == VSR_STORE_APPEND)
                return true;
            if (group->held == HOLD_FENCE &&
                change->type == VSR_STORE_HARD_STATE &&
                ((const struct vsr_hard_state *)change->data)->state ==
                    VSR_HARD_VIEW_CHANGE)
                return true;
        }
    }
    return (group->held == HOLD_FETCH &&
            operation->type == VSR_OP_SNAPSHOT_FETCH) ||
           (group->held == HOLD_INSTALL &&
            operation->type == VSR_OP_SNAPSHOT_INSTALL) ||
           (group->held == HOLD_APPLY && operation->type == VSR_OP_APPLY);
}

/* The held operation is outstanding at the lagging replica. */
static bool holding(const struct group *group)
{
    const struct mem_node *node = lagging(group);
    for (size_t i = 0; i < mem_node_effects(node); i++)
        if (is_held(group, mem_node_effect(node, i)))
            return true;
    return false;
}

static void drive(struct group *group, enum schedule schedule)
{
    const uint32_t answers = group->answers;
    for (uint32_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < group->count; i++) {
            struct mem_node *node = group->nodes[i];
            if (!mem_node_alive(node))
                continue;
            struct mem_step step = mem_node_event(node, NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            progress |=
                step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
            for (size_t j = 0; j < mem_node_effects(node); j++) {
                const struct vsr_op *operation = mem_node_effect(node, j);
                if (schedule == HOLD_LOG && operation->type == VSR_OP_LOAD &&
                    ((const struct vsr_store_read *)operation->data)->type ==
                        VSR_LOAD_LOG)
                    continue;
                if (node == lagging(group) && is_held(group, operation))
                    continue;
                const bool sync = operation->type == VSR_OP_SYNC;
                if (mem_node_complete(node, j, VSR_IO_OK)) {
                    group->syncs += sync;
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(group->cluster); i++) {
            uint64_t to;
            const struct vsr_message *message =
                mem_cluster_message(group->cluster, i, &to);
            const bool answer =
                to == group->lagging && (message->type == VSR_MSG_LOG ||
                                         message->type == VSR_MSG_NEW_STATE);
            if (schedule == PACED && answer && group->answers != answers)
                continue; /* It waits in the queue for the next drive. */
            if (schedule == LATE && to == group->lagging &&
                (message->type == VSR_MSG_START_VIEW ||
                 message->type == VSR_MSG_PREPARE ||
                 message->type == VSR_MSG_COMMIT))
                continue;
            bool drop = !mem_node_alive(mem_cluster_find(group->cluster, to));
            drop |= (schedule == NO_ACKS || schedule == ONE_COPY) &&
                    message->type == VSR_MSG_PREPARE_OK;
            drop |= schedule == ONE_COPY && to == 3 &&
                    message->type == VSR_MSG_PREPARE;
            drop |= schedule == GAP &&
                    ((to >= 4 && message->type == VSR_MSG_PREPARE) ||
                     message->type == VSR_MSG_GET_STATE ||
                     message->type == VSR_MSG_NEW_STATE);
            drop |= schedule == LAG && to == group->lagging &&
                    (message->type == VSR_MSG_PREPARE ||
                     message->type == VSR_MSG_COMMIT);
            drop |= group->gap && to == group->lagging &&
                    message->type == VSR_MSG_PREPARE;
            drop |= schedule == UNSERVED &&
                    (answer || (message->from == group->lagging &&
                                (message->type == VSR_MSG_GET_LOG ||
                                 message->type == VSR_MSG_GET_STATE)));
            drop |= schedule == ALONE && to == group->lagging;
            bool fetch =
                message->type == VSR_MSG_GET_LOG ||
                (message->type == VSR_MSG_GET_STATE &&
                 ((const struct vsr_fetch *)message->body)->first != 0);
            if (drop) {
                mem_cluster_drop(group->cluster, i);
                progress = true;
            } else if (group->mark_partial && to == group->lagging &&
                       message->type == VSR_MSG_NEW_STATE &&
                       ((const struct vsr_state_chunk *)message->body)->first ==
                           0) {
                struct vsr_state_chunk chunk =
                    *(const struct vsr_state_chunk *)message->body;
                chunk.state.partial = 1;
                struct vsr_message partial = *message;
                partial.body = &chunk;
                const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0,
                                                &partial, 1};
                CHECK(mem_node_event(lagging(group), &event).consumed == 1);
                mem_cluster_drop(group->cluster, i);
                group->partial_offers++;
                progress = true;
            } else if (group->mark_partial && to == group->lagging &&
                       message->type == VSR_MSG_RECOVERY_RESPONSE &&
                       ((const struct vsr_recovery *)message->body)->state !=
                           NULL) {
                struct vsr_recovery recovery =
                    *(const struct vsr_recovery *)message->body;
                struct vsr_log_state state = *recovery.state;
                state.partial = 1;
                recovery.state = &state;
                struct vsr_message partial = *message;
                partial.body = &recovery;
                const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0,
                                                &partial, 1};
                CHECK(mem_node_event(lagging(group), &event).consumed == 1);
                mem_cluster_drop(group->cluster, i);
                group->partial_offers++;
                progress = true;
            } else if (mem_cluster_deliver(group->cluster, i)) {
                group->fetches += fetch ? 1 : 0;
                group->answers += answer ? 1 : 0;
                progress = true;
            }
            break;
        }
        mem_cluster_check(group->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static struct group create(uint32_t count, uint32_t durability,
                           uint32_t operations, bool minimum, uint32_t batch)
{
    struct group result = {
        .cluster = mem_cluster_create(), .count = count, .lagging = 3};
    struct vsr_member members[5];
    struct vsr_membership membership = {0, members, count, (count - 1) / 2};
    for (uint32_t i = 0; i < count; i++)
        members[i] = (struct vsr_member){i + 1, VSR_MEMBER_FULL, 0};
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options options = mem_options(i + 1, &membership);
        options.durability = durability;
        options.limits.operations = operations;
        if (minimum) {
            options.limits.transfers = 1;
            options.limits.input_leases = 9;
            options.limits.command_bytes = 32;
            options.limits.result_bytes = 18;
            options.limits.manifest_bytes = 8;
            options.limits.message_bytes = 40;
            options.limits.pinned_payload_bytes = 154;
        }
        options.limits.log_cache_entries = batch;
        options.limits.batch_entries = batch;
        result.nodes[i] = mem_cluster_add(result.cluster, &options);
        mem_node_output_capacity(result.nodes[i], 1);
        CHECK(mem_node_time(result.nodes[i], 0).consumed == 1);
    }
    drive(&result, FAIR);
    for (uint32_t i = 0; i < count; i++)
        CHECK(status(result.nodes[i]).state == VSR_STATE_NORMAL);
    return result;
}

static void command(struct mem_node *node, uint64_t number)
{
    const struct vsr_span span = {"transition-history", 18};
    const struct vsr_blob body = {&span, 18, 1, 0};
    const struct vsr_request request = {
        {{100, number}, 1}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, VSR_IO_OK, number,
                                    &request, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

static void time_all(struct group *group, uint64_t now)
{
    for (uint32_t i = 0; i < group->count; i++)
        if (mem_node_alive(group->nodes[i]))
            CHECK(mem_node_time(group->nodes[i], now).consumed == 1);
}

static void converge(struct group *group, uint64_t first, uint64_t committed)
{
    for (uint64_t round = 0; round < 200; round++) {
        time_all(group, first + round * 5);
        drive(group, FAIR);
        bool ready = true;
        for (uint32_t i = 0; i < group->count; i++) {
            if (!mem_node_alive(group->nodes[i]))
                continue;
            struct vsr_status current = status(group->nodes[i]);
            ready &= current.state == VSR_STATE_NORMAL &&
                     current.committed >= committed &&
                     current.applied >= committed;
        }
        if (ready)
            return;
    }
    CHECK(false);
}

static void inherited_suffix(uint32_t durability, uint32_t operations,
                             bool minimum)
{
    struct group group = create(3, durability, operations, minimum, 1);
    command(group.nodes[0], 1);
    drive(&group, NO_ACKS);
    CHECK(status(group.nodes[0]).committed == 0);
    CHECK(mem_node_replies(group.nodes[0]) == 0);
    mem_node_crash(group.nodes[0]);
    converge(&group, 55, 1);
    CHECK(status(group.nodes[1]).view == 1);
    CHECK(status(group.nodes[1]).primary == 2);
    CHECK(mem_node_history(group.nodes[1], 1)->request.client.lo == 1);
    CHECK(mem_node_restart(group.nodes[0], (struct vsr_id){99, 1}) == VSR_OK);
    converge(&group, 100, 1);
    /* A pre-crash request retry uses the installed indexed client result. */
    command(group.nodes[1], 1);
    drive(&group, FAIR);
    CHECK(mem_node_reply(group.nodes[1], 0, NULL)->status == VSR_REPLY_OK);
    CHECK(mem_node_reply(group.nodes[1], 0, NULL)->op == 1);
    mem_cluster_destroy(group.cluster);
}

static void intact_gap_keeps_vote(void)
{
    struct group group = create(5, VSR_REPLICATED, 2, false, 1);
    command(group.nodes[0], 1);
    drive(&group, GAP);
    time_all(&group, 10);
    drive(&group, GAP);
    CHECK(status(group.nodes[0]).committed == 1);
    CHECK(status(group.nodes[3]).state == VSR_STATE_VIEW_CHANGE);
    CHECK(status(group.nodes[4]).state == VSR_STATE_VIEW_CHANGE);
    /* Only this replica lost volatile replicated storage. The two intact
     * lagging replicas must still help the remaining quorum elect a primary. */
    mem_node_crash(group.nodes[2]);
    CHECK(mem_node_restart(group.nodes[2], (struct vsr_id){99, 3}) == VSR_OK);
    drive(&group, GAP);
    CHECK(status(group.nodes[2]).state == VSR_STATE_RECOVERING);
    converge(&group, 65, 1);
    CHECK(status(group.nodes[0]).view > 0);
    mem_cluster_destroy(group.cluster);
}

static void interrupted_transfer_preserves_suffix(void)
{
    struct group group = create(3, VSR_DURABLE, 4, false, 1);
    command(group.nodes[0], 1);
    drive(&group, ONE_COPY);
    mem_node_crash(group.nodes[0]);
    time_all(&group, 55);
    drive(&group, HOLD_LOG);
    struct mem_store *store = mem_node_store(group.nodes[1]);
    CHECK(mem_store_recovered(store, mem_store_readable(store))->log_end == 2);
    /* Abandon a selected transfer before its indexed LOAD completes. The old
     * endorsed entry must survive both this interruption and another view. */
    time_all(&group, 110);
    drive(&group, HOLD_LOG);
    time_all(&group, 165);
    drive(&group, HOLD_LOG);
    CHECK(mem_store_recovered(store, mem_store_readable(store))->log_end == 2);
    converge(&group, 170, 1);
    mem_cluster_destroy(group.cluster);
}

static void recovered_reconfiguration_fence(void)
{
    struct group group = create(3, VSR_DURABLE, 4, false, 1);
    const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                         {2, VSR_MEMBER_FULL, 0},
                                         {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {1, members, 3, 1};
    const struct vsr_request request = {
        {{101, 1}, 1}, 0, VSR_REQUEST_RECONFIGURE, 0, &next};
    const struct vsr_event input = {VSR_EVENT_REQUEST, VSR_IO_OK, 1, &request,
                                    1};
    CHECK(mem_node_event(group.nodes[0], &input).consumed == 1);
    drive(&group, NO_ACKS);
    CHECK(status(group.nodes[0]).committed == 0);
    mem_node_crash(group.nodes[0]);
    CHECK(mem_node_restart(group.nodes[0], (struct vsr_id){99, 1}) == VSR_OK);
    /* Messages racing LOAD_RECOVERY cannot cause a STORE against unknown
     * identity/frontiers or advance a view before durable recovery finishes. */
    const struct vsr_nonce nonce = {{2, 1}, 1};
    const struct vsr_message early = {
        {1, 1}, 0, 9, 2, VSR_MSG_START_VIEW_CHANGE, 0, 0, &nonce};
    const struct vsr_event message = {VSR_EVENT_MESSAGE, 0, 0, &early, 1};
    CHECK(mem_node_event(group.nodes[0], &message).consumed == 1);
    drive(&group, NO_ACKS);
    CHECK(status(group.nodes[0]).state == VSR_STATE_NORMAL);
    CHECK(status(group.nodes[0]).view == 0);
    command(group.nodes[0], 2);
    drive(&group, NO_ACKS);
    CHECK(mem_node_replies(group.nodes[0]) == 1);
    CHECK(mem_node_reply(group.nodes[0], 0, NULL)->status == VSR_REPLY_BUSY);
    struct mem_store *store = mem_node_store(group.nodes[0]);
    CHECK(mem_store_recovered(store, mem_store_readable(store))->log_end == 2);
    mem_cluster_destroy(group.cluster);
}

/* "A range fetch asks for as many entries as its byte budget and
 * batch_entries allow." A backup that missed fifty committed entries
 * installs the new primary's log through GET_LOG in batches, not one entry
 * per round trip. */
static void batched_log_transfer(void)
{
    struct group group = create(3, VSR_DURABLE, 8, false, 8);
    for (uint64_t number = 1; number <= 50; number++) {
        command(group.nodes[0], number);
        drive(&group, LAG);
    }
    CHECK(status(group.nodes[0]).committed == 50);
    CHECK(status(group.nodes[2]).committed == 0);
    mem_node_crash(group.nodes[0]);
    group.fetches = 0;
    converge(&group, 55, 50);
    CHECK(status(group.nodes[2]).primary == 2);
    CHECK(mem_node_history(group.nodes[2], 50)->request.client.lo == 50);
    CHECK(group.fetches >= 1 && group.fetches <= 8);
    mem_cluster_destroy(group.cluster);
}

/* The clock of the slow transfers: one tick is less than retry_ns, and
 * SEVERAL is four times view_timeout_ns. At a tick for each entry, MANY
 * missed entries outlast SEVERAL, and FEW outlast one view timeout. */
enum { TICK = 4, VIEW_TIMEOUT = 50, SEVERAL = 200, MANY = 60, FEW = 16 };

/* How the lagging replica's transfer starts. */
enum origin {
    CATCH_UP,        /* A heartbeat of view 0 shows it the gap. */
    AFTER_START_VIEW /* Replica 1 crashes; replica 2 opens view 1. */
};

static void tick(struct group *group, uint64_t *now, enum schedule schedule)
{
    *now += TICK;
    time_all(group, *now);
    drive(group, schedule);
}

/* A group at TIME 0 whose lagging replica missed this many committed
 * entries. With checkpoint set the others have closed the first half of them
 * in one, so the transfer adopts it before it fetches the rest. */
static struct group lagging_group(uint64_t replica, uint64_t missed,
                                  uint32_t batch, bool checkpoint)
{
    struct group group = create(3, VSR_DURABLE, 8, false, batch);
    const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, VSR_IO_OK, 0, NULL, 0};
    group.lagging = replica;
    for (uint64_t number = 1; number <= missed; number++) {
        command(group.nodes[0], number);
        drive(&group, LAG);
        if (!checkpoint || number != missed / 2)
            continue;
        for (uint32_t i = 0; i < group.count; i++) {
            if (group.nodes[i] == lagging(&group))
                continue;
            CHECK(mem_node_event(group.nodes[i], &hint).consumed == 1);
            drive(&group, LAG);
            CHECK(status(group.nodes[i]).checkpoint_op == number);
        }
    }
    CHECK(status(group.nodes[0]).committed == missed);
    CHECK(status(lagging(&group)).committed == 0);
    return group;
}

/* Advances the clock until the lagging replica's transfer has begun, in the
 * view it returns. */
static uint64_t begin_transfer(struct group *group, uint64_t *now,
                               enum origin origin, enum schedule schedule)
{
    const uint64_t view = origin == AFTER_START_VIEW ? 1 : 0;
    const struct mem_node *source = group->nodes[view];
    if (origin == AFTER_START_VIEW)
        mem_node_crash(group->nodes[0]);
    /* A primary sends again the PREPAREs a backup missed, so the next COMMIT
     * shows a gap only if those are lost too. */
    group->gap = origin == CATCH_UP;
    for (uint32_t round = 0; round < 100; round++) {
        tick(group, now, schedule);
        const struct vsr_status current = status(group->nodes[view]);
        if (current.state == VSR_STATE_NORMAL && current.view == view &&
            status(lagging(group)).state != VSR_STATE_NORMAL) {
            CHECK(mem_node_id(source) == current.primary);
            CHECK(status(lagging(group)).view == view);
            group->gap = false;
            return view;
        }
    }
    CHECK(false);
}

/* Every live replica is in this view, and only the lagging one may be other
 * than NORMAL there. */
static void check_view(struct group *group, uint64_t view)
{
    for (uint32_t i = 0; i < group->count; i++) {
        if (!mem_node_alive(group->nodes[i]))
            continue;
        const struct vsr_status current = status(group->nodes[i]);
        CHECK(current.view == view);
        CHECK(group->nodes[i] == lagging(group) ||
              current.state == VSR_STATE_NORMAL);
    }
}

/* Pins that a transfer whose source serves it keeps the view for as long as
 * it takes: several view timeouts spent on chunks that each come within
 * retry_ns, or on one held operation of the lagging replica. The transfer
 * ends NORMAL in the same view with the primary's history. */
static void slow_transfer(enum origin origin, enum held held)
{
    const bool chunks = held == HOLD_NOTHING;
    const uint64_t missed = chunks ? MANY : FEW;
    const enum schedule schedule = chunks ? PACED : FAIR;
    struct group group = lagging_group(
        3, missed, chunks ? 1 : 8, held == HOLD_FETCH || held == HOLD_INSTALL);
    uint64_t now = 0;
    group.held = held;
    const uint64_t view = begin_transfer(&group, &now, origin, schedule);
    struct mem_node *primary = group.nodes[view];
    const uint64_t start = now;
    uint64_t held_since = VSR_NO_DEADLINE;
    while (status(lagging(&group)).state != VSR_STATE_NORMAL) {
        CHECK(now < start + 2 * SEVERAL);
        check_view(&group, view);
        if (group.held != HOLD_NOTHING && holding(&group)) {
            if (held_since == VSR_NO_DEADLINE)
                held_since = now;
            else if (now >= held_since + SEVERAL)
                group.held = HOLD_NOTHING;
        }
        tick(&group, &now, schedule);
    }
    CHECK(now >= start + SEVERAL);
    CHECK(group.held == HOLD_NOTHING);
    CHECK(!chunks || group.answers >= missed);
    /* Nothing the transfer left behind moves the view later. */
    for (const uint64_t end = now + SEVERAL; now < end;) {
        check_view(&group, view);
        tick(&group, &now, FAIR);
    }
    command(primary, missed + 1);
    converge(&group, now, missed + 1);
    check_view(&group, view);
    CHECK(mem_node_applied(lagging(&group)) == missed + 1);
    CHECK(mem_node_checksum(lagging(&group)) == mem_node_checksum(primary));
    mem_cluster_destroy(group.cluster);
}

/* Pins that the offer a transfer selects renews the timer its round began
 * with: it comes when most of the view timeout has passed, and the view holds
 * for as long again although no chunk follows. */
static void late_offer(enum origin origin)
{
    const bool catch_up = origin == CATCH_UP;
    const enum schedule waiting = catch_up ? UNSERVED : LATE;
    struct group group = lagging_group(3, FEW, 1, false);
    uint64_t now = 0;
    const uint64_t view = begin_transfer(&group, &now, origin, waiting);
    const uint64_t start = now;
    while (now < start + VIEW_TIMEOUT - 2 * TICK) {
        tick(&group, &now, waiting);
        check_view(&group, view);
    }
    CHECK(group.answers == 0);
    tick(&group, &now, catch_up ? PACED : UNSERVED);
    CHECK(group.answers == (catch_up ? 1 : 0));
    for (const uint64_t end = now + VIEW_TIMEOUT - 2 * TICK; now < end;) {
        check_view(&group, view);
        tick(&group, &now, UNSERVED);
    }
    check_view(&group, view);
    mem_cluster_destroy(group.cluster);
}

/* Pins that a source's death still ends the transfer, by the lagging
 * replica's own timer, and that the survivors go on in a later view. The
 * primary dies while a chunk request is out, or while a chunk's STORE is
 * held. A heartbeat of a later view does not stand in for the source. The
 * STORE is held for longer than the view timeout: the replica waits for its
 * disk and elects no one until the STORE completes, and its timer then acts at
 * once (decisions/stuck-disk-stands-aside). */
static void dead_source(enum held held)
{
    struct group group = lagging_group(3, FEW, 1, false);
    uint64_t now = 0;
    CHECK(begin_transfer(&group, &now, CATCH_UP, PACED) == 0);
    for (uint32_t i = 0; i < 3; i++)
        tick(&group, &now, PACED);
    group.held = held;
    /* Long enough for a heartbeat: with the STORE held it counts. */
    for (uint32_t i = 0; i < 4; i++)
        tick(&group, &now, held == HOLD_NOTHING ? UNSERVED : PACED);
    CHECK(holding(&group) == (held != HOLD_NOTHING));
    check_view(&group, 0);
    CHECK(status(lagging(&group)).state == VSR_STATE_VIEW_CHANGE);
    mem_node_crash(group.nodes[0]);
    /* The other survivor's election would move the lagging replica too, so
     * nothing reaches it until it has left the view by itself. */
    uint64_t limit = now + VIEW_TIMEOUT;
    const struct vsr_message later = {{1, 1},         0, 1, 2,
                                      VSR_MSG_COMMIT, 0, 0, NULL};
    const struct vsr_event heartbeat = {VSR_EVENT_MESSAGE, VSR_IO_OK, 0, &later,
                                        1};
    while (status(lagging(&group)).view == 0) {
        if (now > limit && group.held != HOLD_NOTHING) {
            CHECK((status(lagging(&group)).waiting & VSR_WAITING_STORE) != 0);
            group.held = HOLD_NOTHING;
            limit = now + TICK;
        }
        CHECK(now <= limit);
        CHECK(mem_node_event(lagging(&group), &heartbeat).consumed == 1);
        tick(&group, &now, ALONE);
    }
    /* Its timer ran out while its STORE was held. */
    CHECK(group.held == HOLD_NOTHING && !holding(&group));
    converge(&group, now, FEW);
    const uint64_t view = status(group.nodes[1]).view;
    CHECK(view > 0);
    CHECK(status(lagging(&group)).view == view);
    const uint64_t primary = status(group.nodes[1]).primary;
    CHECK(primary != 1);
    command(group.nodes[primary - 1], FEW + 1);
    now += 1000; /* Past the last TIME converge can have used. */
    converge(&group, now, FEW + 1);
    mem_cluster_destroy(group.cluster);
}

/* Pins that a primary whose PREPAREs and COMMITs arrive, but which answers
 * no fetch, is replaced within a view timeout of the last answer taken: the
 * chunk before the fetches are lost, or with no chunk the transfer's start. */
static void silent_source(enum origin origin, uint32_t chunks)
{
    struct group group = lagging_group(3, FEW, 1, false);
    uint64_t now = 0;
    const uint64_t view =
        begin_transfer(&group, &now, origin, chunks == 0 ? UNSERVED : PACED);
    for (uint32_t i = 0; i < chunks; i++) {
        const uint32_t answers = group.answers;
        tick(&group, &now, PACED);
        CHECK(group.answers == answers + 1);
    }
    const uint64_t last = now;
    const uint32_t answers = group.answers;
    for (uint64_t number = FEW + 1; status(lagging(&group)).view == view;
         number++) {
        CHECK(now <= last + VIEW_TIMEOUT); /* The next tick at most. */
        check_view(&group, view);
        command(group.nodes[view], number);
        tick(&group, &now, UNSERVED);
    }
    CHECK(status(lagging(&group)).view == view + 1);
    CHECK(group.answers == answers);
    mem_cluster_destroy(group.cluster);
}

/* Pins that a new primary's own transfer is not renewed by the chunks it
 * takes: the group has no primary until it ends, so it stays bounded. */
static void bounded_primary_transfer(void)
{
    struct group group = lagging_group(2, FEW, 1, false);
    uint64_t now = 0;
    mem_node_crash(group.nodes[0]);
    while (status(lagging(&group)).view == 0) {
        CHECK(now < 2 * VIEW_TIMEOUT);
        tick(&group, &now, PACED);
    }
    /* The other survivor's election would move the new primary too, so its
     * clock stands still until the new primary has left the view by itself. */
    const uint64_t entered = now;
    while (status(lagging(&group)).view == 1) {
        CHECK(now <= entered + VIEW_TIMEOUT);
        now += TICK;
        CHECK(mem_node_time(lagging(&group), now).consumed == 1);
        drive(&group, PACED);
    }
    CHECK(group.answers >= 2);
    converge(&group, now, FEW);
    mem_cluster_destroy(group.cluster);
}

/* The same valid reply, nonce and history must be usable once the partial
 * bit is cleared. A discovery for catch-up or warm-up, and a response to a
 * quorum recovery, cannot start a fetch with the bit set. */
static void reject_partial(uint32_t state)
{
    struct group g = lagging_group(3, 1, 4, false);
    uint64_t now = 0;
    g.mark_partial = true;
    if (state == VSR_STATE_VIEW_CHANGE) {
        (void)begin_transfer(&g, &now, CATCH_UP, FAIR);
    } else if (state == VSR_STATE_RECOVERING) {
        struct mem_node *node = lagging(&g);
        mem_node_crash(node);
        mem_node_lose_disk(node);
        CHECK(mem_node_restart(node, (struct vsr_id){3, 2}) == VSR_OK);
    } else {
        const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                             {2, VSR_MEMBER_FULL, 0},
                                             {3, VSR_MEMBER_FULL, 0}};
        const struct vsr_membership seed = {0, members, 3, 1};
        struct vsr_options options = mem_options(4, &seed);
        options.start_mode = VSR_START_JOIN;
        options.join_role = VSR_MEMBER_FULL;
        options.limits.log_cache_entries = options.limits.batch_entries = 4;
        g.lagging = 4;
        g.nodes[g.count++] = mem_cluster_add(g.cluster, &options);
    }
    for (unsigned i = 0; g.partial_offers == 0; ++i) {
        CHECK(i < 100);
        tick(&g, &now, FAIR);
    }
    CHECK(status(lagging(&g)).state == state);
    CHECK(status(lagging(&g)).committed == 0 && g.fetches == 0);
    g.mark_partial = false;
    for (unsigned i = 0; status(lagging(&g)).applied != 1; ++i) {
        CHECK(i < 100);
        tick(&g, &now, FAIR);
    }
    CHECK(g.fetches != 0);
    mem_cluster_destroy(g.cluster);
}

/* Exercise real request, view-change and restart recovery traffic through an
 * entire epoch. None of it should ask the disk to flush. */
static void replicated_without_sync(void)
{
    struct group g = create(3, VSR_REPLICATED, 8, false, 4);
    command(g.nodes[0], 1);
    drive(&g, FAIR);
    CHECK(status(g.nodes[0]).committed == 1);
    mem_node_crash(g.nodes[0]);
    uint64_t now = 0;
    for (unsigned i = 0; status(g.nodes[1]).view == 0 ||
                         status(g.nodes[1]).state != VSR_STATE_NORMAL ||
                         status(g.nodes[2]).state != VSR_STATE_NORMAL;
         i++) {
        CHECK(i < 100);
        tick(&g, &now, FAIR);
    }
    CHECK(status(g.nodes[1]).primary == 2);
    CHECK(mem_node_restart(g.nodes[0], (struct vsr_id){1, 2}) == VSR_OK);
    converge(&g, now + 1, 1);
    CHECK(status(g.nodes[0]).view == status(g.nodes[1]).view);
    CHECK(g.syncs == 0);
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    inherited_suffix(VSR_DURABLE, 1, false);
    inherited_suffix(VSR_DURABLE, 8, false);
    inherited_suffix(VSR_REPLICATED, 1, false);
    inherited_suffix(VSR_REPLICATED, 8, false);
    inherited_suffix(VSR_DURABLE, 1, true);
    inherited_suffix(VSR_REPLICATED, 1, true);
    intact_gap_keeps_vote();
    interrupted_transfer_preserves_suffix();
    recovered_reconfiguration_fence();
    batched_log_transfer();
    for (enum origin origin = CATCH_UP; origin <= AFTER_START_VIEW; origin++) {
        slow_transfer(origin, HOLD_NOTHING);
        slow_transfer(origin, HOLD_FETCH);
        slow_transfer(origin, HOLD_INSTALL);
        slow_transfer(origin, HOLD_CHUNK);
        slow_transfer(origin, HOLD_APPLY);
        late_offer(origin);
        silent_source(origin, 0);
        silent_source(origin, 3);
    }
    slow_transfer(CATCH_UP, HOLD_FENCE);
    dead_source(HOLD_NOTHING);
    dead_source(HOLD_CHUNK);
    bounded_primary_transfer();
    reject_partial(VSR_STATE_VIEW_CHANGE);
    reject_partial(VSR_STATE_WARMING);
    reject_partial(VSR_STATE_RECOVERING);
    replicated_without_sync();
    return 0;
}
