#include "config.h"

#include "checkpoint.h"
#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

enum { HEARTBEAT = 10 };
static const struct vsr_member full_members[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership all_full = {0, full_members, 3, 1};

struct trace {
    size_t captures;
    size_t fetches;
    size_t syncs;
    size_t installs;
    size_t drops;
};

struct schedule {
    uint64_t blocked_types;
    bool block_publication;
    bool block_advertisements;
    bool duplicate_transfer;
};

static const struct schedule held_advertisements = {.block_advertisements =
                                                        true};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool publication(const struct vsr_op *operation)
{
    if (operation->type == VSR_OP_STORE) {
        const struct vsr_store *store = operation->data;
        for (uint32_t i = 0; i < store->count; i++) {
            if (store->changes[i].type == VSR_STORE_PUBLISH_CHECKPOINT ||
                store->changes[i].type == VSR_STORE_RESTORE_CHECKPOINT)
                return true;
        }
    }
    return false;
}

static void record(struct trace *trace, uint32_t type)
{
    switch (type) {
    case VSR_OP_SNAPSHOT_CAPTURE:
        trace->captures++;
        break;
    case VSR_OP_SNAPSHOT_FETCH:
        trace->fetches++;
        break;
    case VSR_OP_SNAPSHOT_SYNC:
        trace->syncs++;
        break;
    case VSR_OP_SNAPSHOT_INSTALL:
        trace->installs++;
        break;
    case VSR_OP_SNAPSHOT_DROP:
        trace->drops++;
        break;
    default:
        break;
    }
}

/* Only CAPTURE, INSTALL and DROP name a store revision. */
static void check_task(const struct vsr_op *operation)
{
    if (operation->type == VSR_OP_SNAPSHOT_FETCH ||
        operation->type == VSR_OP_SNAPSHOT_SYNC) {
        const struct vsr_snapshot_task *task = operation->data;
        CHECK(task->sequence == 0);
    }
}

static void drive(struct mem_cluster *cluster, struct mem_node **nodes,
                  size_t count, const struct schedule *schedule,
                  struct trace *traces)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (size_t i = 0; i < count; i++) {
            if (!mem_node_alive(nodes[i]))
                continue;
            const struct mem_step step = mem_node_event(nodes[i], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(nodes[i]); j++) {
                const struct vsr_op *operation = mem_node_effect(nodes[i], j);
                const uint32_t type = operation->type;
                check_task(operation);
                if ((schedule->blocked_types & (UINT64_C(1) << type)) != 0 ||
                    (schedule->block_publication && publication(operation)))
                    continue;
                if (mem_node_complete(nodes[i], j, VSR_IO_OK)) {
                    record(&traces[i], type);
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
            const struct vsr_message *message =
                mem_cluster_message(cluster, i, NULL);
            if (schedule->block_advertisements &&
                message->type == VSR_MSG_CHECKPOINT)
                continue;
            if (schedule->duplicate_transfer &&
                (message->type == VSR_MSG_RECOVERY_RESPONSE ||
                 message->type == VSR_MSG_NEW_STATE ||
                 message->type == VSR_MSG_LOG)) {
                /* Deliver the copy immediately, so it cannot be recursively
                 * duplicated by a later scheduling iteration. */
                mem_cluster_duplicate(cluster, i);
                const size_t duplicate = mem_cluster_messages(cluster) - 1;
                if (!mem_cluster_deliver(cluster, duplicate))
                    mem_cluster_drop(cluster, duplicate);
            }
            if (mem_cluster_deliver(cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void run(struct mem_cluster *cluster, struct mem_node **nodes,
                size_t count, struct trace *traces)
{
    const struct schedule schedule = {0};
    drive(cluster, nodes, count, &schedule, traces);
}

static void tick(struct mem_node **nodes, size_t count, uint64_t now)
{
    for (size_t i = 0; i < count; i++)
        CHECK(mem_node_time(nodes[i], now).consumed == 1);
}

static void start_full_group(struct mem_cluster *cluster,
                             struct mem_node **nodes, uint32_t durability)
{
    for (uint64_t id = 1; id <= 3; id++) {
        struct vsr_options options = mem_options(id, &all_full);
        CHECK(options.heartbeat_ns == HEARTBEAT);
        options.durability = durability;
        nodes[id - 1] = mem_cluster_add(cluster, &options);
    }
    tick(nodes, 3, 0);
}

static void hint(struct mem_node *node)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

static void submit(struct mem_node *node, uint64_t client, uint64_t route)
{
    const struct vsr_span spans[] = {{"immutable", 9}, {" snapshot", 9}};
    const struct vsr_blob command = {spans, 18, 2, 0};
    const struct vsr_request request = {
        {{100, client}, 1}, 0, VSR_REQUEST_COMMAND, 0, &command};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &request, 1};
    const struct mem_step step = mem_node_event(node, &event);
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    CHECK(step.consumed == 1);
}

static const struct vsr_reply *reply(struct mem_node *node, uint64_t route)
{
    for (size_t i = mem_node_replies(node); i > 0; i--) {
        uint64_t found;
        const struct vsr_reply *answer = mem_node_reply(node, i - 1, &found);
        if (found == route)
            return answer;
    }
    CHECK(false);
    return NULL;
}

static size_t effect(struct mem_node *node, uint32_t type)
{
    for (size_t i = 0; i < mem_node_effects(node); i++) {
        if (mem_node_effect(node, i)->type == type)
            return i;
    }
    CHECK(false);
    return 0;
}

static bool outstanding(struct mem_node *node, uint32_t type)
{
    for (size_t i = 0; i < mem_node_effects(node); i++) {
        if (mem_node_effect(node, i)->type == type)
            return true;
    }
    return false;
}

/* No STORE of the checkpoint at op was issued: none is outstanding and the
 * store's latest revision names another one, or none. */
static void assert_unpublished(struct mem_node *node, uint64_t op)
{
    const struct vsr_recovered *stored = mem_store_recovered(
        mem_node_store(node), mem_store_readable(mem_node_store(node)));
    for (size_t i = 0; i < mem_node_effects(node); i++)
        CHECK(!publication(mem_node_effect(node, i)));
    CHECK(stored != NULL);
    CHECK(stored->checkpoint == NULL || stored->checkpoint->op != op);
}

static void assert_checkpoint(struct mem_node *node, uint64_t op)
{
    const struct vsr_status current = status(node);
    const struct vsr_recovered *stored = mem_store_recovered(
        mem_node_store(node), mem_store_readable(mem_node_store(node)));
    CHECK(current.checkpoint_op == op);
    CHECK(stored != NULL && stored->checkpoint != NULL);
    CHECK(stored->checkpoint->op == op);
    CHECK(stored->checkpoint->view == mem_node_history(node, op)->view);
    CHECK(stored->log_begin == op + 1);
}

static struct mem_node *single(struct mem_cluster *cluster, uint32_t durability,
                               bool minimum)
{
    const struct vsr_member member = {1, VSR_MEMBER_FULL, 0};
    const struct vsr_membership membership = {0, &member, 1, 0};
    struct vsr_options options = mem_options(1, &membership);
    options.durability = durability;
    options.limits.log_cache_entries = 4;
    options.limits.batch_entries = 2;
    options.limits.client_cache_entries = 1;
    if (minimum) {
        options.limits.transfers = 1;
        options.limits.input_leases = options.limits.transfers + 8u;
        options.limits.command_bytes = 18;
        options.limits.result_bytes = 18;
        options.limits.manifest_bytes = 8;
        options.limits.message_bytes = 26;
        options.limits.pinned_payload_bytes = 112;
        {
            struct vsr_options insufficient = options;
            struct vsr_layout layout;
            insufficient.limits.input_leases--;
            CHECK(vsr_layout(&insufficient, &layout) == VSR_ELIMIT);
            insufficient = options;
            insufficient.limits.pinned_payload_bytes--;
            CHECK(vsr_layout(&insufficient, &layout) == VSR_ELIMIT);
        }
    }
    struct mem_node *node = mem_cluster_add(cluster, &options);
    mem_node_output_capacity(node, 1);
    CHECK(mem_node_time(node, 0).consumed == 1);
    return node;
}

static void capture_trim_and_restart(uint32_t durability, bool minimum)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, durability, minimum)};
    struct trace traces[] = {{0}};
    run(cluster, nodes, 1, traces);
    CHECK(status(nodes[0]).state == VSR_STATE_NORMAL);
    for (uint64_t i = 1; i <= 4; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 1, traces);
        CHECK(reply(nodes[0], i)->status == VSR_REPLY_OK);
    }
    hint(nodes[0]);
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 4);
    CHECK(traces[0].captures == 1);
    CHECK(traces[0].syncs == 1);
    CHECK(mem_store_entry(mem_node_store(nodes[0]),
                          mem_store_readable(mem_node_store(nodes[0])),
                          1) == NULL);
    submit(nodes[0], 1, 100);
    run(cluster, nodes, 1, traces);
    CHECK(reply(nodes[0], 100)->status == VSR_REPLY_OK);
    CHECK(reply(nodes[0], 100)->op == 1);
    CHECK(status(nodes[0]).applied == 4);
    /* The retained suffix exceeds both cache and storage transaction size. */
    for (uint64_t i = 5; i <= 9; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 1, traces);
        CHECK(reply(nodes[0], i)->status == VSR_REPLY_OK);
    }
    if (durability == VSR_DURABLE) {
        const uint64_t checksum = mem_node_checksum(nodes[0]);
        mem_node_crash(nodes[0]);
        CHECK(mem_node_restart(nodes[0], (struct vsr_id){1, 2}) == VSR_OK);
        CHECK(mem_node_time(nodes[0], 0).consumed == 1);
        run(cluster, nodes, 1, traces);
        CHECK(status(nodes[0]).state == VSR_STATE_NORMAL);
        CHECK(status(nodes[0]).applied == 9);
        CHECK(mem_node_checksum(nodes[0]) == checksum);
        CHECK(traces[0].installs == 2);
        /* The recovered snapshot is on media already. */
        CHECK(traces[0].syncs == 1);
        submit(nodes[0], 1, 101);
        run(cluster, nodes, 1, traces);
        CHECK(reply(nodes[0], 101)->op == 1);
        CHECK(status(nodes[0]).applied == 9);
    }
    hint(nodes[0]);
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 9);
    CHECK(traces[0].syncs == 2);
    CHECK(traces[0].drops == 1);
    submit(nodes[0], 10, 10);
    run(cluster, nodes, 1, traces);
    CHECK(reply(nodes[0], 10)->status == VSR_REPLY_OK);
    CHECK(status(nodes[0]).applied == 10);
    mem_cluster_destroy(cluster);
}

static void delayed_snapshot_does_not_rewind(uint32_t durability)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, durability, false)};
    struct trace traces[] = {{0}};
    struct schedule schedule = {UINT64_C(1) << VSR_OP_SNAPSHOT_CAPTURE, false,
                                false, false};
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &schedule, traces);
    {
        const size_t capture = effect(nodes[0], VSR_OP_SNAPSHOT_CAPTURE);
        const struct vsr_snapshot_task *task =
            mem_node_effect(nodes[0], capture)->data;
        CHECK(task->op == 1 && task->checkpoint->view == 0);
        CHECK(mem_node_execute(nodes[0], capture, VSR_IO_OK));
    }
    submit(nodes[0], 2, 2);
    drive(cluster, nodes, 1, &schedule, traces);
    CHECK(status(nodes[0]).applied == 1);
    CHECK(status(nodes[0]).checkpoint_op == 0);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_CAPTURE),
                            VSR_IO_OK));
    traces[0].captures++;
    schedule.blocked_types = UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC;
    drive(cluster, nodes, 1, &schedule, traces);
    CHECK(status(nodes[0]).applied == 2);
    CHECK(outstanding(nodes[0], VSR_OP_SNAPSHOT_SYNC));
    submit(nodes[0], 3, 3);
    drive(cluster, nodes, 1, &schedule, traces);
    /* No commit waits for the snapshot to reach the media. */
    CHECK(status(nodes[0]).committed == 3);
    CHECK(status(nodes[0]).applied == 3);
    CHECK(reply(nodes[0], 3)->status == VSR_REPLY_OK);
    CHECK(status(nodes[0]).checkpoint_op == 0);
    assert_unpublished(nodes[0], 1);
    /* Performed is not yet completed: only the completion lets it publish. */
    CHECK(mem_node_execute(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_SYNC),
                           VSR_IO_OK));
    drive(cluster, nodes, 1, &schedule, traces);
    assert_unpublished(nodes[0], 1);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_SYNC),
                            VSR_IO_OK));
    traces[0].syncs++;
    schedule.blocked_types = 0;
    schedule.block_publication = true;
    drive(cluster, nodes, 1, &schedule, traces);
    CHECK(status(nodes[0]).checkpoint_op == 0);
    CHECK(status(nodes[0]).applied == 3);
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 1);
    CHECK(status(nodes[0]).applied == 3);
    CHECK(reply(nodes[0], 2)->op == 2 && reply(nodes[0], 3)->op == 3);
    CHECK(traces[0].syncs == 1);
    mem_cluster_destroy(cluster);
}

static void failed_snapshot_sync_fences(uint32_t durability, int code)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, durability, false)};
    struct trace traces[] = {{0}};
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC, false,
                                  false, false};
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &held, traces);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_SYNC),
                            code));
    run(cluster, nodes, 1, traces);
    {
        struct vsr_status failed;
        vsr_get_status(mem_node_core(nodes[0]), &failed);
        CHECK(failed.state == VSR_STATE_FAILED);
        CHECK(failed.failure.code == VSR_FAILURE_SNAPSHOT);
        CHECK(failed.failure.operation_type == VSR_OP_SNAPSHOT_SYNC);
        CHECK(failed.failure.status == code);
        CHECK(failed.checkpoint_op == 0);
    }
    assert_unpublished(nodes[0], 1);
    mem_cluster_destroy(cluster);
}

static struct vsr_id snapshot_of(struct mem_node *node, uint32_t type)
{
    const struct vsr_snapshot_task *task =
        mem_node_effect(node, effect(node, type))->data;
    return task->checkpoint->id;
}

static bool same_id(struct vsr_id a, struct vsr_id b)
{
    return a.hi == b.hi && a.lo == b.lo;
}

static struct vsr_id stored_snapshot(struct mem_node *node)
{
    const struct vsr_recovered *stored = mem_store_recovered(
        mem_node_store(node), mem_store_readable(mem_node_store(node)));
    CHECK(stored != NULL && stored->checkpoint != NULL);
    return stored->checkpoint->id;
}

/* A SNAPSHOT_SYNC that ends RETRY costs the image, not the replica: it goes on
 * serving, drops that image at once and captures another after retry_ns. */
static void lost_capture_is_taken_again(uint32_t durability)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, durability, false)};
    struct trace traces[] = {{0}};
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC, false,
                                  false, false};
    struct vsr_id images[4];
    uint64_t now = 0;
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &held, traces);
    for (uint64_t failures = 1; failures <= 3; failures++) {
        images[failures - 1] = snapshot_of(nodes[0], VSR_OP_SNAPSHOT_SYNC);
        CHECK(mem_node_complete(
            nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_SYNC), VSR_IO_RETRY));
        submit(nodes[0], failures + 1, failures + 1);
        drive(cluster, nodes, 1, &held, traces);
        CHECK(reply(nodes[0], failures + 1)->status == VSR_REPLY_OK);
        CHECK(status(nodes[0]).state == VSR_STATE_NORMAL);
        CHECK(status(nodes[0]).applied == failures + 1);
        CHECK(status(nodes[0]).checkpoint_op == 0);
        CHECK(traces[0].drops == failures);
        CHECK(mem_node_time(nodes[0], now + 4).consumed == 1);
        drive(cluster, nodes, 1, &held, traces);
        CHECK(traces[0].captures == failures);
        now += 5;
        CHECK(mem_node_time(nodes[0], now).consumed == 1);
        drive(cluster, nodes, 1, &held, traces);
        CHECK(traces[0].captures == failures + 1);
        assert_unpublished(nodes[0], failures);
    }
    images[3] = snapshot_of(nodes[0], VSR_OP_SNAPSHOT_SYNC);
    for (size_t i = 0; i < 3; i++)
        CHECK(!same_id(images[i], images[3]));
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 4);
    CHECK(same_id(stored_snapshot(nodes[0]), images[3]));
    CHECK(traces[0].captures == 4 && traces[0].drops == 3);
    CHECK(traces[0].syncs == 1);
    CHECK(mem_store_entry(mem_node_store(nodes[0]),
                          mem_store_readable(mem_node_store(nodes[0])),
                          4) == NULL);
    mem_cluster_destroy(cluster);
}

/* The DROP of a lost image doesn't wait for the next capture, but once it
 * failed it waits for retry_ns like any other. */
static void lost_capture_drop_retries(void)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, VSR_DURABLE, false)};
    struct trace traces[] = {{0}};
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC |
                                      UINT64_C(1) << VSR_OP_SNAPSHOT_DROP,
                                  false, false, false};
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &held, traces);
    const struct vsr_id image = snapshot_of(nodes[0], VSR_OP_SNAPSHOT_SYNC);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_SYNC),
                            VSR_IO_RETRY));
    drive(cluster, nodes, 1, &held, traces);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_DROP),
                            VSR_IO_RETRY));
    CHECK(mem_node_time(nodes[0], 4).consumed == 1);
    drive(cluster, nodes, 1, &held, traces);
    CHECK(!outstanding(nodes[0], VSR_OP_SNAPSHOT_DROP));
    CHECK(traces[0].captures == 1);
    CHECK(mem_node_time(nodes[0], 5).consumed == 1);
    drive(cluster, nodes, 1, &held, traces);
    CHECK(same_id(snapshot_of(nodes[0], VSR_OP_SNAPSHOT_DROP), image));
    CHECK(traces[0].captures == 2);
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 1);
    CHECK(traces[0].drops == 1);
    mem_cluster_destroy(cluster);
}

/* While stopping, the completion is consumed and nothing follows it. */
static void lost_capture_while_stopping(uint32_t durability)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, durability, false)};
    struct trace traces[] = {{0}};
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC, false,
                                  false, false};
    const struct vsr_event stop = {VSR_EVENT_STOP, 0, 0, NULL, 0};
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &held, traces);
    CHECK(mem_node_event(nodes[0], &stop).consumed == 1);
    CHECK(status(nodes[0]).state == VSR_STATE_STOPPING);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_SYNC),
                            VSR_IO_RETRY));
    run(cluster, nodes, 1, traces);
    CHECK(status(nodes[0]).state == VSR_STATE_STOPPED);
    CHECK(traces[0].captures == 1 && traces[0].drops == 0);
    CHECK(mem_node_leases(nodes[0]) == 0 && mem_node_effects(nodes[0]) == 0);
    CHECK(vsr_deinit(mem_node_core(nodes[0])) == VSR_OK);
    mem_cluster_destroy(cluster);
}

/* A DROP names the last revision the core relies on when it issues the op:
 * the durable one, or the readable one under VSR_REPLICATED. A failed DROP is
 * issued again, long after the publication that replaced the snapshot. */
static void drop_names_safe_revision(uint32_t durability)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, durability, false)};
    struct trace traces[] = {{0}};
    struct schedule schedule = {UINT64_C(1) << VSR_OP_SNAPSHOT_DROP, false,
                                false, false};
    uint64_t first;
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 2, 2);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &schedule, traces);
    CHECK(status(nodes[0]).checkpoint_op == 2);
    {
        const size_t drop = effect(nodes[0], VSR_OP_SNAPSHOT_DROP);
        const struct vsr_snapshot_task *task =
            mem_node_effect(nodes[0], drop)->data;
        CHECK(task->checkpoint->op == 1);
        first = task->sequence;
        CHECK(first != 0);
        CHECK(mem_node_complete(nodes[0], drop, VSR_IO_RETRY));
    }
    submit(nodes[0], 3, 3);
    drive(cluster, nodes, 1, &schedule, traces);
    /* Under VSR_DURABLE this one is stored, but not yet safe. */
    schedule.blocked_types |= UINT64_C(1) << VSR_OP_SYNC;
    submit(nodes[0], 4, 4);
    drive(cluster, nodes, 1, &schedule, traces);
    CHECK(!outstanding(nodes[0], VSR_OP_SNAPSHOT_DROP));
    CHECK(mem_node_time(nodes[0], 5).consumed == 1);
    drive(cluster, nodes, 1, &schedule, traces);
    {
        const size_t drop = effect(nodes[0], VSR_OP_SNAPSHOT_DROP);
        const struct vsr_snapshot_task *task =
            mem_node_effect(nodes[0], drop)->data;
        const struct vsr_status current = status(nodes[0]);
        CHECK(task->checkpoint->op == 1);
        CHECK(task->sequence > first);
        if (durability == VSR_DURABLE) {
            CHECK(current.durable_sequence < current.stored_sequence);
            CHECK(task->sequence == current.durable_sequence);
        } else {
            CHECK(task->sequence == current.stored_sequence);
        }
    }
    run(cluster, nodes, 1, traces);
    CHECK(traces[0].drops == 1);
    mem_cluster_destroy(cluster);
}

static void recovered_anchor_at_log_tip(void)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, VSR_DURABLE, false)};
    struct trace traces[] = {{0}};
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 1);
    mem_node_crash(nodes[0]);
    CHECK(mem_node_restart(nodes[0], (struct vsr_id){1, 2}) == VSR_OK);
    CHECK(mem_node_time(nodes[0], 0).consumed == 1);
    run(cluster, nodes, 1, traces);
    CHECK(status(nodes[0]).state == VSR_STATE_NORMAL);
    CHECK(status(nodes[0]).applied == 1);
    CHECK(traces[0].installs == 2);
    submit(nodes[0], 2, 2);
    run(cluster, nodes, 1, traces);
    CHECK(reply(nodes[0], 2)->status == VSR_REPLY_OK);
    CHECK(status(nodes[0]).applied == 2);
    mem_cluster_destroy(cluster);
}

static void distinct_full_coverage_for_witness(uint32_t durability)
{
    const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                         {2, VSR_MEMBER_FULL, 0},
                                         {3, VSR_MEMBER_WITNESS, 0}};
    const struct vsr_membership membership = {0, members, 3, 1};
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[3];
    struct trace traces[3] = {{0}};
    struct schedule schedule = {0, false, true, false};
    for (uint32_t i = 0; i < 3; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);
        options.durability = durability;
        nodes[i] = mem_cluster_add(cluster, &options);
        CHECK(mem_node_time(nodes[i], 0).consumed == 1);
    }
    run(cluster, nodes, 3, traces);
    for (uint64_t i = 1; i <= 6; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 3, traces);
    }
    for (uint32_t i = 0; i < 3; i++)
        CHECK(mem_node_time(nodes[i], 10).consumed == 1);
    run(cluster, nodes, 3, traces);
    CHECK(status(nodes[2]).committed == 6);
    hint(nodes[0]);
    drive(cluster, nodes, 3, &schedule, traces);
    {
        bool duplicated = false;
        for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
            uint64_t to;
            const struct vsr_message *message =
                mem_cluster_message(cluster, i, &to);
            if (message->type == VSR_MSG_CHECKPOINT && to == 3) {
                mem_cluster_duplicate(cluster, i);
                mem_cluster_duplicate(cluster, i);
                duplicated = true;
                break;
            }
        }
        CHECK(duplicated);
    }
    run(cluster, nodes, 3, traces);
    CHECK(status(nodes[2]).checkpoint_op == 0);
    CHECK(mem_store_recovered(mem_node_store(nodes[2]),
                              mem_store_readable(mem_node_store(nodes[2])))
              ->log_begin == 1);
    hint(nodes[1]);
    run(cluster, nodes, 3, traces);
    CHECK(status(nodes[2]).checkpoint_op == 6);
    CHECK(mem_store_recovered(mem_node_store(nodes[2]),
                              mem_store_readable(mem_node_store(nodes[2])))
              ->log_begin == 7);
    CHECK(traces[2].captures == 0 && traces[2].fetches == 0 &&
          traces[2].syncs == 0);
    CHECK(traces[2].installs == 0 && traces[2].drops == 0);
    mem_cluster_destroy(cluster);
}

/* docs/protocol.md: published images are announced only in a group with a
 * witness. Drain the network except for CHECKPOINT, so no send can escape
 * observation. Query the checkpoint module's deadline, not the protocol's. */
static void all_full_announcements(bool deadline)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[3];
    struct trace traces[3] = {{0}};
    start_full_group(cluster, nodes, VSR_DURABLE);
    run(cluster, nodes, 3, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 3, traces);
    tick(nodes, 3, HEARTBEAT);
    run(cluster, nodes, 3, traces);
    for (size_t i = 0; i < 3; i++)
        hint(nodes[i]);
    for (uint64_t now = HEARTBEAT; now <= 4 * HEARTBEAT; now += HEARTBEAT) {
        tick(nodes, 3, now);
        drive(cluster, nodes, 3, &held_advertisements, traces);
        for (size_t i = 0; i < 3; i++) {
            CHECK(status(nodes[i]).state == VSR_STATE_NORMAL);
            assert_checkpoint(nodes[i], 1);
            if (deadline) {
                CHECK(mem_node_event(nodes[i], NULL).deadline !=
                      VSR_NO_DEADLINE);
                CHECK(vsr_checkpoint_deadline(mem_node_core(nodes[i])) ==
                      VSR_NO_DEADLINE);
            }
        }
        if (!deadline)
            CHECK(mem_cluster_messages(cluster) == 0);
    }
    mem_cluster_destroy(cluster);
}

static void capture_retry_and_stop(void)
{
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[] = {single(cluster, VSR_DURABLE, false)};
    struct trace traces[] = {{0}};
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_CAPTURE, false,
                                  false, false};
    run(cluster, nodes, 1, traces);
    submit(nodes[0], 1, 1);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &held, traces);
    CHECK(mem_node_complete(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_CAPTURE),
                            VSR_IO_RETRY));
    run(cluster, nodes, 1, traces);
    CHECK(status(nodes[0]).checkpoint_op == 0);
    CHECK(traces[0].captures == 0);
    CHECK(mem_node_time(nodes[0], 4).consumed == 1);
    run(cluster, nodes, 1, traces);
    CHECK(traces[0].captures == 0);
    CHECK(mem_node_time(nodes[0], 5).consumed == 1);
    run(cluster, nodes, 1, traces);
    assert_checkpoint(nodes[0], 1);
    submit(nodes[0], 2, 2);
    run(cluster, nodes, 1, traces);
    hint(nodes[0]);
    drive(cluster, nodes, 1, &held, traces);
    CHECK(mem_node_execute(nodes[0], effect(nodes[0], VSR_OP_SNAPSHOT_CAPTURE),
                           VSR_IO_OK));
    {
        const struct vsr_event stop = {VSR_EVENT_STOP, 0, 0, NULL, 0};
        CHECK(mem_node_event(nodes[0], &stop).consumed == 1);
    }
    CHECK(status(nodes[0]).state == VSR_STATE_STOPPING);
    run(cluster, nodes, 1, traces);
    CHECK(status(nodes[0]).state == VSR_STATE_STOPPED);
    CHECK(mem_node_leases(nodes[0]) == 0 && mem_node_effects(nodes[0]) == 0);
    CHECK(vsr_deinit(mem_node_core(nodes[0])) == VSR_OK);
    mem_cluster_destroy(cluster);
}

/* Two members of three publish a checkpoint at op 4 and commit up to op 9. The
 * third starts only then, in this mode: recovering without its store, or
 * lagging as a new member that missed everything. Either way only their
 * snapshot can give it the first four operations. */
static struct mem_cluster *late_member(uint32_t durability, uint32_t start_mode,
                                       struct mem_node **nodes,
                                       struct trace *traces)
{
    const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                         {2, VSR_MEMBER_FULL, 0},
                                         {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership membership = {0, members, 3, 1};
    struct mem_cluster *cluster = mem_cluster_create();
    for (uint32_t i = 0; i < 2; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);
        options.durability = durability;
        options.limits.log_cache_entries = 4;
        options.limits.batch_entries = 2;
        nodes[i] = mem_cluster_add(cluster, &options);
        CHECK(mem_node_time(nodes[i], 0).consumed == 1);
    }
    run(cluster, nodes, 2, traces);
    for (uint64_t i = 1; i <= 4; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 2, traces);
    }
    for (uint32_t i = 0; i < 2; i++)
        CHECK(mem_node_time(nodes[i], 10).consumed == 1);
    run(cluster, nodes, 2, traces);
    hint(nodes[0]);
    hint(nodes[1]);
    run(cluster, nodes, 2, traces);
    assert_checkpoint(nodes[0], 4);
    assert_checkpoint(nodes[1], 4);
    for (uint64_t i = 5; i <= 9; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 2, traces);
    }
    while (mem_cluster_messages(cluster) != 0)
        mem_cluster_drop(cluster, 0);
    {
        struct vsr_options options = mem_options(3, &membership);
        options.start_mode = start_mode;
        options.durability = durability;
        options.limits.log_cache_entries = 4;
        options.limits.batch_entries = 2;
        nodes[2] = mem_cluster_add(cluster, &options);
        CHECK(mem_node_time(nodes[2], 0).consumed == 1);
    }
    return cluster;
}

static void recovery_fetch_with_duplicates(uint32_t durability)
{
    struct mem_node *nodes[3];
    struct trace traces[3] = {{0}};
    struct mem_cluster *cluster =
        late_member(durability, VSR_START_RECOVER, nodes, traces);
    struct schedule duplicates = {UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC, false,
                                  false, true};
    drive(cluster, nodes, 3, &duplicates, traces);
    /* The fetched snapshot is restored only once it is on media, and the rest
     * of the group commits meanwhile. */
    CHECK(traces[2].fetches >= 1 && traces[2].installs == 0);
    CHECK(outstanding(nodes[2], VSR_OP_SNAPSHOT_SYNC));
    assert_unpublished(nodes[2], 4);
    submit(nodes[0], 10, 10);
    drive(cluster, nodes, 3, &duplicates, traces);
    CHECK(reply(nodes[0], 10)->status == VSR_REPLY_OK);
    CHECK(mem_node_execute(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_SYNC),
                           VSR_IO_OK));
    drive(cluster, nodes, 3, &duplicates, traces);
    assert_unpublished(nodes[2], 4);
    duplicates.blocked_types = 0;
    drive(cluster, nodes, 3, &duplicates, traces);
    CHECK(traces[2].syncs == 1);
    CHECK(status(nodes[2]).state == VSR_STATE_NORMAL);
    /* A heartbeat tells it of the last commitment. */
    for (uint32_t i = 0; i < 3; i++)
        CHECK(mem_node_time(nodes[i], 20).consumed == 1);
    drive(cluster, nodes, 3, &duplicates, traces);
    CHECK(status(nodes[2]).applied == 10);
    CHECK(mem_node_checksum(nodes[2]) == mem_node_checksum(nodes[0]));
    CHECK(traces[2].fetches >= 1 && traces[2].installs >= 1);
    CHECK(status(nodes[2]).checkpoint_op == 4);
    CHECK(traces[2].drops == 0);
    /* Duplicate messages/fetches share the one local snapshot hold. Replacing
     * that image must issue exactly one DROP for it. */
    hint(nodes[2]);
    run(cluster, nodes, 3, traces);
    assert_checkpoint(nodes[2], 10);
    CHECK(traces[2].syncs == 2);
    CHECK(traces[2].drops == 1);
    /* A crash after the write-behind reached the media recovers the snapshot,
     * which needs no second SNAPSHOT_SYNC, even where recovery from a quorum
     * adopts it again. */
    {
        struct mem_store *store = mem_node_store(nodes[2]);
        const size_t fetches = traces[2].fetches;
        CHECK(mem_store_sync(store, mem_store_readable(store)) == VSR_IO_OK);
        mem_node_crash(nodes[2]);
        CHECK(mem_node_restart(nodes[2], (struct vsr_id){3, 2}) == VSR_OK);
        CHECK(mem_node_time(nodes[2], 20).consumed == 1);
        run(cluster, nodes, 3, traces);
        CHECK(status(nodes[2]).state == VSR_STATE_NORMAL);
        CHECK(status(nodes[2]).checkpoint_op == 10);
        CHECK(status(nodes[2]).applied == 10);
        CHECK(traces[2].fetches == fetches && traces[2].syncs == 2);
    }
    mem_cluster_destroy(cluster);
}

static void reconfigure(struct mem_node *node,
                        const struct vsr_membership *next)
{
    const uint64_t epoch = next->epoch;
    const struct vsr_request request = {
        {{200, 1}, epoch}, epoch - 1, VSR_REQUEST_RECONFIGURE, 0, next};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, 200 + epoch, &request,
                                    1};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

/* Deliver one current-epoch promise, optionally with a duplicate from the
 * same member. The announced image must be the one held before reconfiguration. */
static bool deliver_coverage(struct mem_cluster *cluster, uint64_t from,
                             uint64_t witness, struct vsr_id image, uint64_t op,
                             bool duplicate)
{
    for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(cluster, i, &to);
        if (to != witness || message->from != from ||
            message->type != VSR_MSG_CHECKPOINT || message->epoch != 1)
            continue;
        const struct vsr_checkpoint *checkpoint = message->body;
        CHECK(message->number == op && checkpoint->op == op);
        CHECK(same_id(checkpoint->id, image));
        if (duplicate) {
            mem_cluster_duplicate(cluster, i);
            CHECK(mem_cluster_deliver(cluster,
                                      mem_cluster_messages(cluster) - 1));
        }
        CHECK(mem_cluster_deliver(cluster, i));
        return true;
    }
    return false;
}

static uint64_t log_begin(struct mem_node *node)
{
    const struct mem_store *store = mem_node_store(node);
    const struct vsr_recovered *stored =
        mem_store_recovered(store, mem_store_readable(store));
    CHECK(stored != NULL);
    return stored->log_begin;
}

/* A first witness, admitted from a warmed learner or demoted from a full
 * member, already holds the prefix the donors captured. Block CHECKPOINT
 * while it installs, then let distinct promises (not transfer) free its log. */
static void first_witness(uint32_t durability, bool admitted)
{
    enum { COVERED = 4 };
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[4];
    struct trace traces[4] = {{0}};
    struct vsr_id images[2];
    const size_t count = admitted ? 4 : 3;
    struct mem_node *witness;
    uint64_t now = HEARTBEAT;
    start_full_group(cluster, nodes, durability);
    run(cluster, nodes, 3, traces);
    for (uint64_t op = 1; op <= COVERED; op++) {
        submit(nodes[0], op, op);
        run(cluster, nodes, 3, traces);
    }
    tick(nodes, 3, now);
    run(cluster, nodes, 3, traces);
    if (admitted) {
        struct vsr_options options = mem_options(count, &all_full);
        options.start_mode = VSR_START_JOIN;
        options.join_role = VSR_MEMBER_WITNESS;
        options.durability = durability;
        nodes[count - 1] = mem_cluster_add(cluster, &options);
    }
    witness = nodes[count - 1];
    if (admitted) {
        for (unsigned round = 0; status(witness).committed < COVERED; round++) {
            CHECK(round < 20);
            now += HEARTBEAT;
            tick(nodes, count, now);
            run(cluster, nodes, count, traces);
        }
        CHECK(status(witness).state == VSR_STATE_WARMING);
    }
    CHECK(status(witness).committed == COVERED && log_begin(witness) == 1);
    for (size_t i = 0; i < 2; i++)
        hint(nodes[i]);
    drive(cluster, nodes, count, &held_advertisements, traces);
    for (size_t i = 0; i < 2; i++) {
        assert_checkpoint(nodes[i], COVERED);
        images[i] = stored_snapshot(nodes[i]);
        CHECK(traces[i].captures == 1);
    }

    struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                   {2, VSR_MEMBER_FULL, 0},
                                   {3, VSR_MEMBER_FULL, 0},
                                   {4, VSR_MEMBER_WITNESS, 0}};
    members[count - 1].role = VSR_MEMBER_WITNESS;
    const struct vsr_membership next = {1, members, (uint32_t)count, 1};
    reconfigure(nodes[0], &next);
    for (unsigned round = 0;; round++) {
        drive(cluster, nodes, count, &held_advertisements, traces);
        const struct vsr_status current = status(witness);
        if (current.epoch == 1 && current.state == VSR_STATE_NORMAL &&
            current.configuration->phase == VSR_EPOCH_STEADY)
            break;
        CHECK(round < 20);
        now += HEARTBEAT;
        tick(nodes, count, now);
    }
    CHECK(status(witness).role == VSR_MEMBER_WITNESS);
    CHECK(status(witness).checkpoint_op == 0 && log_begin(witness) == 1);
    now += HEARTBEAT;
    tick(nodes, count, now);
    drive(cluster, nodes, count, &held_advertisements, traces);
    CHECK(deliver_coverage(cluster, 1, count, images[0], COVERED, true));
    drive(cluster, nodes, count, &held_advertisements, traces);
    CHECK(status(witness).checkpoint_op == 0 && log_begin(witness) == 1);
    CHECK(deliver_coverage(cluster, 2, count, images[1], COVERED, false));
    drive(cluster, nodes, count, &held_advertisements, traces);
    CHECK(status(witness).checkpoint_op == COVERED);
    CHECK(log_begin(witness) == COVERED + 1);
    for (size_t i = 0; i < count; i++)
        CHECK(traces[i].captures == (i < 2 ? 1u : 0u));
    CHECK(traces[count - 1].fetches == 0);
    mem_cluster_destroy(cluster);
}

/* Advance every member's clock until node 3 has an operation of this type.
 * No member hears of another's checkpoint meanwhile. */
static void await(struct mem_cluster *cluster, struct mem_node **nodes,
                  uint32_t type, uint64_t *now, struct trace *traces)
{
    const struct schedule held = {UINT64_C(1) << type, false, true, false};
    drive(cluster, nodes, 3, &held, traces);
    for (size_t i = 0; i < 100 && !outstanding(nodes[2], type); i++) {
        *now += 5;
        for (size_t j = 0; j < 3; j++)
            CHECK(mem_node_time(nodes[j], *now).consumed == 1);
        drive(cluster, nodes, 3, &held, traces);
    }
    CHECK(outstanding(nodes[2], type));
}

/* A heartbeat tells node 3 of the last commitment. */
static void assert_caught_up(struct mem_cluster *cluster,
                             struct mem_node **nodes, uint64_t now,
                             struct trace *traces)
{
    run(cluster, nodes, 3, traces);
    for (size_t i = 0; i < 3; i++)
        CHECK(mem_node_time(nodes[i], now + 10).consumed == 1);
    run(cluster, nodes, 3, traces);
    CHECK(status(nodes[2]).state == VSR_STATE_NORMAL);
    CHECK(status(nodes[2]).role == VSR_MEMBER_FULL);
    CHECK(status(nodes[2]).applied == status(nodes[0]).applied);
    CHECK(mem_node_checksum(nodes[2]) == mem_node_checksum(nodes[0]));
}

/* A fetched snapshot that a SNAPSHOT_SYNC loses is dropped, never restored, and
 * fetched again by a later round. */
enum lost_fetch {
    LOST_FETCH,
    LOST_ABANDONED, /* The adoption is given up before the completion. */
    LOST_DROP_FAILS /* Its first DROP fails: no round may adopt it till then. */
};

static void lost_fetch_is_taken_again(uint32_t durability, uint32_t start_mode,
                                      enum lost_fetch how)
{
    struct mem_node *nodes[3];
    struct trace traces[3] = {{0}};
    struct mem_cluster *cluster =
        late_member(durability, start_mode, nodes, traces);
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_SYNC, false,
                                  false, false};
    uint64_t now = 10;
    await(cluster, nodes, VSR_OP_SNAPSHOT_SYNC, &now, traces);
    const uint64_t first =
        mem_node_effect(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_SYNC))->id;
    const size_t installs = traces[2].installs;
    CHECK(traces[2].fetches == 1);
    if (how == LOST_ABANDONED) {
        /* The member's election timeout ends its catch-up for a view change,
         * which can adopt nothing until the outstanding SNAPSHOT_SYNC ends. */
        now += 100;
        CHECK(mem_node_time(nodes[2], now).consumed == 1);
        drive(cluster, nodes, 3, &held, traces);
        CHECK(status(nodes[2]).view > 0);
        CHECK(mem_node_effect(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_SYNC))
                  ->id == first);
    }
    CHECK(mem_node_complete(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_SYNC),
                            VSR_IO_RETRY));
    CHECK(status(nodes[2]).state != VSR_STATE_NORMAL);
    if (how == LOST_DROP_FAILS) {
        await(cluster, nodes, VSR_OP_SNAPSHOT_DROP, &now, traces);
        CHECK(mem_node_complete(
            nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_DROP), VSR_IO_RETRY));
    }
    await(cluster, nodes, VSR_OP_SNAPSHOT_SYNC, &now, traces);
    CHECK(traces[2].fetches == 2 && traces[2].installs == installs);
    assert_unpublished(nodes[2], 4);
    assert_caught_up(cluster, nodes, now, traces);
    CHECK(status(nodes[2]).checkpoint_op == 4);
    CHECK(traces[2].fetches == 2 && traces[2].drops == 1);
    mem_cluster_destroy(cluster);
}

/* A demoted member keeps its donor image until the new epoch's full members
 * cover it. The snapshot then stays its published anchor, so the DROP relies
 * on the stored role instead of on a replacement. Promoted again, it fetches
 * and synchronizes a snapshot anew. */
static void demoted_donor_drops_and_returns(uint32_t durability)
{
    struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                   {2, VSR_MEMBER_FULL, 0},
                                   {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership membership = {0, members, 3, 1};
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[3];
    struct trace traces[3] = {{0}};
    const struct schedule held = {UINT64_C(1) << VSR_OP_SNAPSHOT_DROP, false,
                                  false, false};
    for (uint32_t i = 0; i < 3; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);
        options.durability = durability;
        nodes[i] = mem_cluster_add(cluster, &options);
        CHECK(mem_node_time(nodes[i], 0).consumed == 1);
    }
    run(cluster, nodes, 3, traces);
    for (uint64_t i = 1; i <= 4; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 3, traces);
    }
    for (uint32_t i = 0; i < 3; i++)
        CHECK(mem_node_time(nodes[i], 10).consumed == 1);
    run(cluster, nodes, 3, traces);
    for (uint32_t i = 0; i < 3; i++)
        hint(nodes[i]);
    run(cluster, nodes, 3, traces);
    for (uint32_t i = 0; i < 3; i++)
        assert_checkpoint(nodes[i], 4);

    members[2].role = VSR_MEMBER_WITNESS;
    struct vsr_membership next = {1, members, 3, 1};
    reconfigure(nodes[0], &next);
    drive(cluster, nodes, 3, &held, traces);
    CHECK(status(nodes[2]).role == VSR_MEMBER_WITNESS);
    for (uint32_t i = 0; i < 3; i++)
        CHECK(mem_node_time(nodes[i], 20).consumed == 1);
    drive(cluster, nodes, 3, &held, traces);
    {
        const struct vsr_snapshot_task *task =
            mem_node_effect(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_DROP))
                ->data;
        const struct vsr_status current = status(nodes[2]);
        CHECK(task->checkpoint->op == 4 && current.checkpoint_op == 4);
        CHECK(task->sequence == (durability == VSR_DURABLE
                                     ? current.durable_sequence
                                     : current.stored_sequence));
    }
    run(cluster, nodes, 3, traces);
    CHECK(traces[2].drops == 1 && traces[2].syncs == 1);

    members[2].role = VSR_MEMBER_FULL;
    next.epoch = 2;
    reconfigure(nodes[0], &next);
    run(cluster, nodes, 3, traces);
    CHECK(status(nodes[2]).role == VSR_MEMBER_FULL);
    CHECK(status(nodes[2]).state == VSR_STATE_NORMAL);
    CHECK(status(nodes[2]).applied == 6);
    CHECK(mem_node_checksum(nodes[2]) == mem_node_checksum(nodes[0]));
    CHECK(traces[2].fetches == 1 && traces[2].syncs == 2);
    mem_cluster_destroy(cluster);
}

/* A promoted witness fetches the very snapshot its published anchor names, and
 * a SNAPSHOT_SYNC loses it. The handoff guards every other image until it
 * completes, and it completes only once that snapshot is fetched again: so
 * neither the guard nor the anchor holds back the DROP of the lost image. */
static void lost_promotion_is_taken_again(uint32_t durability)
{
    struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                   {2, VSR_MEMBER_FULL, 0},
                                   {3, VSR_MEMBER_WITNESS, 0}};
    const struct vsr_membership membership = {0, members, 3, 1};
    struct mem_cluster *cluster = mem_cluster_create();
    struct mem_node *nodes[3];
    struct trace traces[3] = {{0}};
    uint64_t now = 10;
    for (uint32_t i = 0; i < 3; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);
        options.durability = durability;
        nodes[i] = mem_cluster_add(cluster, &options);
        CHECK(mem_node_time(nodes[i], 0).consumed == 1);
    }
    run(cluster, nodes, 3, traces);
    for (uint64_t i = 1; i <= 4; i++) {
        submit(nodes[0], i, i);
        run(cluster, nodes, 3, traces);
    }
    for (uint32_t i = 0; i < 3; i++)
        CHECK(mem_node_time(nodes[i], now).consumed == 1);
    run(cluster, nodes, 3, traces);
    for (uint32_t i = 0; i < 2; i++) {
        hint(nodes[i]);
        run(cluster, nodes, 3, traces);
    }
    CHECK(status(nodes[2]).checkpoint_op == 4);

    members[2].role = VSR_MEMBER_FULL;
    struct vsr_membership next = {1, members, 3, 1};
    reconfigure(nodes[0], &next);
    await(cluster, nodes, VSR_OP_SNAPSHOT_SYNC, &now, traces);
    CHECK(same_id(snapshot_of(nodes[2], VSR_OP_SNAPSHOT_SYNC),
                  stored_snapshot(nodes[2])));
    CHECK(mem_node_complete(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_SYNC),
                            VSR_IO_RETRY));
    await(cluster, nodes, VSR_OP_SNAPSHOT_FETCH, &now, traces);
    CHECK(traces[2].drops == 1);
    {
        /* The anchor outlives the image: it is the next FETCH's basis. */
        const struct vsr_snapshot_task *task =
            mem_node_effect(nodes[2], effect(nodes[2], VSR_OP_SNAPSHOT_FETCH))
                ->data;
        CHECK(task->basis != NULL);
        CHECK(same_id(task->basis->id, stored_snapshot(nodes[2])));
    }
    CHECK(traces[2].fetches == 1 && traces[2].installs == 0);
    assert_caught_up(cluster, nodes, now, traces);
    CHECK(traces[2].fetches == 2 && traces[2].drops == 1);
    mem_cluster_destroy(cluster);
}

static bool selected(int argc, char **argv, const char *name)
{
    return argc == 1 || strcmp(argv[1], name) == 0;
}

int main(int argc, char **argv)
{
    unsigned int count = 0;
    CHECK(argc <= 2);
    if (selected(argc, argv, "durable")) {
        capture_trim_and_restart(VSR_DURABLE, false);
        count++;
    }
    if (selected(argc, argv, "replicated")) {
        capture_trim_and_restart(VSR_REPLICATED, false);
        count++;
    }
    if (selected(argc, argv, "minimum")) {
        capture_trim_and_restart(VSR_DURABLE, true);
        count++;
    }
    if (selected(argc, argv, "delayed")) {
        delayed_snapshot_does_not_rewind(VSR_DURABLE);
        delayed_snapshot_does_not_rewind(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "sync-failure")) {
        for (int code = VSR_IO_NOT_FOUND; code <= VSR_IO_CANCELLED; code++) {
            failed_snapshot_sync_fences(VSR_DURABLE, code);
            failed_snapshot_sync_fences(VSR_REPLICATED, code);
        }
        count++;
    }
    if (selected(argc, argv, "lost-capture")) {
        lost_capture_is_taken_again(VSR_DURABLE);
        lost_capture_is_taken_again(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "lost-capture-drop")) {
        lost_capture_drop_retries();
        count++;
    }
    if (selected(argc, argv, "lost-capture-stop")) {
        lost_capture_while_stopping(VSR_DURABLE);
        lost_capture_while_stopping(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "lost-fetch")) {
        lost_fetch_is_taken_again(VSR_DURABLE, VSR_START_RECOVER, LOST_FETCH);
        lost_fetch_is_taken_again(VSR_REPLICATED, VSR_START_RECOVER,
                                  LOST_FETCH);
        lost_fetch_is_taken_again(VSR_DURABLE, VSR_START_NEW, LOST_FETCH);
        lost_fetch_is_taken_again(VSR_REPLICATED, VSR_START_NEW, LOST_FETCH);
        count++;
    }
    if (selected(argc, argv, "lost-fetch-abandoned")) {
        lost_fetch_is_taken_again(VSR_DURABLE, VSR_START_NEW, LOST_ABANDONED);
        lost_fetch_is_taken_again(VSR_REPLICATED, VSR_START_NEW,
                                  LOST_ABANDONED);
        count++;
    }
    if (selected(argc, argv, "lost-fetch-drop")) {
        lost_fetch_is_taken_again(VSR_DURABLE, VSR_START_RECOVER,
                                  LOST_DROP_FAILS);
        lost_fetch_is_taken_again(VSR_REPLICATED, VSR_START_RECOVER,
                                  LOST_DROP_FAILS);
        count++;
    }
    if (selected(argc, argv, "lost-promotion")) {
        lost_promotion_is_taken_again(VSR_DURABLE);
        lost_promotion_is_taken_again(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "drop-durable")) {
        drop_names_safe_revision(VSR_DURABLE);
        count++;
    }
    if (selected(argc, argv, "drop-replicated")) {
        drop_names_safe_revision(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "tip-restart")) {
        recovered_anchor_at_log_tip();
        count++;
    }
    if (selected(argc, argv, "witness")) {
        distinct_full_coverage_for_witness(VSR_DURABLE);
        distinct_full_coverage_for_witness(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "all-full-sends")) {
        all_full_announcements(false);
        count++;
    }
    if (selected(argc, argv, "all-full-deadline")) {
        all_full_announcements(true);
        count++;
    }
    if (selected(argc, argv, "admitted-witness")) {
        first_witness(VSR_DURABLE, true);
        first_witness(VSR_REPLICATED, true);
        count++;
    }
    if (selected(argc, argv, "demoted-witness-trim")) {
        first_witness(VSR_DURABLE, false);
        first_witness(VSR_REPLICATED, false);
        count++;
    }
    if (selected(argc, argv, "retry-stop")) {
        capture_retry_and_stop();
        count++;
    }
    if (selected(argc, argv, "fetch-durable")) {
        recovery_fetch_with_duplicates(VSR_DURABLE);
        count++;
    }
    if (selected(argc, argv, "fetch-replicated")) {
        recovery_fetch_with_duplicates(VSR_REPLICATED);
        count++;
    }
    if (selected(argc, argv, "demoted-durable")) {
        demoted_donor_drops_and_returns(VSR_DURABLE);
        count++;
    }
    if (selected(argc, argv, "demoted-replicated")) {
        demoted_donor_drops_and_returns(VSR_REPLICATED);
        count++;
    }
    CHECK(count != 0);
    return 0;
}
