#include "config.h"

#include "lib/check.h"
#include "protocol.h"

#include <stdlib.h>

/* The replicated hard-state barriers (decisions/few-records-are-flushed).
 * Feed the real STORE issuance path directly: the restart round that raises a
 * promise or enters a later number cannot yet generate those records. Leave
 * boot's LOAD unanswered so no unrelated replica state machine runs. The test
 * is the host, delivering STORE and SYNC completions independently. */
struct fixture {
    struct vsr *core;
    struct vsr_op store;
    struct vsr_op sync;
};

static void poll(struct fixture *f, const struct vsr_event *event)
{
    struct vsr_op ops[16];
    struct vsr_update update = {.ops = ops, .capacity = 16};
    CHECK(vsr_step(f->core, event, &update) == VSR_OK);
    CHECK(event == NULL || update.consumed == 1);
    CHECK((update.flags & VSR_UPDATE_MORE) == 0);
    for (uint32_t i = 0; i < update.count; ++i) {
        switch (ops[i].type) {
        case VSR_OP_STORE:
            CHECK(f->store.id == 0);
            f->store = ops[i];
            break;
        case VSR_OP_SYNC:
            CHECK(f->sync.id == 0);
            f->sync = ops[i];
            break;
        case VSR_OP_RECLAIM: {
            struct vsr_event done = {VSR_EVENT_COMPLETE, VSR_IO_OK, ops[i].id,
                                     NULL, 0};
            poll(f, &done);
            break;
        }
        default:
            CHECK(ops[i].type == VSR_OP_LOAD);
            break;
        }
    }
    CHECK(f->core->status.failure.code == VSR_FAILURE_NONE);
}

static void complete(struct fixture *f, struct vsr_op *op)
{
    CHECK(op->id != 0);
    struct vsr_event done = {VSR_EVENT_COMPLETE, VSR_IO_OK, op->id, NULL, 0};
    *op = (struct vsr_op){0};
    poll(f, &done);
}

static void issue(struct fixture *f, const struct vsr_hard_state *hard,
                  bool flush)
{
    const uint64_t before = vsr_protocol(f->core)->safe_sequence;
    const struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, hard};
    uint64_t sequence = 0;
    CHECK(vsr_protocol_store(f->core, &change, 1, NULL, 0, hard->committed + 1,
                             hard->committed, 0, &sequence));
    poll(f, NULL);
    CHECK(((const struct vsr_store *)f->store.data)->sequence == sequence);
    CHECK((f->sync.id != 0) == flush);
    if (flush)
        CHECK(f->sync.arg == sequence);
    complete(f, &f->store);
    CHECK(f->core->status.stored_sequence == sequence);
    if (flush) {
        CHECK(f->core->status.durable_sequence < sequence);
        CHECK(vsr_protocol(f->core)->safe_sequence == before);
        complete(f, &f->sync);
        CHECK(f->core->status.durable_sequence == sequence);
    }
    CHECK(vsr_protocol(f->core)->safe_sequence == sequence);
    CHECK(f->sync.id == 0);
}

int main(void)
{
    const struct vsr_member member = {1, VSR_MEMBER_FULL, 0};
    const struct vsr_membership group0 = {0, &member, 1, 0};
    const struct vsr_membership group1 = {1, &member, 1, 0};
    const struct vsr_epoch epoch0 = {&group0, NULL, 0, VSR_EPOCH_STEADY, 0};
    struct vsr_epoch epoch1 = {&group1, &group0, 3, VSR_EPOCH_TRANSFERRING, 0};
    const struct vsr_options options = {
        .cluster = {1, 1},
        .incarnation = {1, 2},
        .replica = 1,
        .seed = &group0,
        .limits = {.operations = 8,
                   .input_leases = 16,
                   .pending_requests = 4,
                   .pending_reads = 4,
                   .transfers = 4,
                   .log_cache_entries = 8,
                   .client_cache_entries = 8,
                   .batch_entries = 4,
                   .work_per_step = 64,
                   .command_bytes = 64,
                   .result_bytes = 32,
                   .manifest_bytes = 64,
                   .message_bytes = 256,
                   .pinned_payload_bytes = 2048},
        .heartbeat_ns = 10,
        .view_timeout_ns = 30,
        .retry_ns = 5,
        .transfer_timeout_ns = 100,
        .start_mode = VSR_START_NEW,
        .durability = VSR_REPLICATED,
    };
    struct vsr_layout layout;
    CHECK(vsr_layout(&options, &layout) == VSR_OK);
    void *memory = aligned_alloc(layout.alignment, layout.size);
    CHECK(memory != NULL);
    struct fixture f = {0};
    CHECK(vsr_init(memory, layout.size, &options, &f.core) == VSR_OK);
    struct vsr_hard_state hard = {
        .epoch = &epoch0, .role = VSR_MEMBER_FULL, .state = VSR_HARD_NORMAL};
    issue(&f, &hard, false);
    hard.committed = 2;
    issue(&f, &hard, false); /* An ordinary commitment. */
    hard.state = VSR_HARD_VIEW_CHANGE;
    hard.view = 1;
    issue(&f, &hard, false);
    hard.state = VSR_HARD_NORMAL;
    hard.last_normal_view = hard.view;
    issue(&f, &hard, false);
    hard.state = VSR_HARD_RECOVERING;
    hard.recovery_owed = VSR_OWED_RESTART;
    issue(&f, &hard, false);
    hard.state = VSR_HARD_NORMAL;
    hard.recovery_owed = VSR_OWED_NONE;
    issue(&f, &hard, false);
    CHECK(f.core->status.durable_sequence == 0);

    hard.epoch = &epoch1;
    hard.state = VSR_HARD_TRANSITIONING;
    hard.view = hard.last_normal_view = 0;
    issue(&f, &hard, false); /* Knows the epoch, still lacks its boundary. */
    hard.committed = 3;
    issue(&f, &hard, true);
    epoch1.phase = VSR_EPOCH_INSTALLED;
    hard.state = VSR_HARD_NORMAL;
    issue(&f, &hard, true);
    ++hard.committed;
    issue(&f, &hard, false); /* Still INSTALLED; no new vote fence. */
    epoch1.phase = VSR_EPOCH_STEADY;
    issue(&f, &hard, false);

    hard.promised = VSR_VIEW_FIRST(1) + 1;
    issue(&f, &hard, true);
    hard.state = VSR_HARD_RECOVERING;
    hard.view = VSR_VIEW_FIRST(1);
    issue(&f, &hard, false); /* A view alone is not a last normal view. */
    hard.state = VSR_HARD_NORMAL;
    hard.last_normal_view = hard.view;
    issue(&f, &hard, true);
    hard.view++;
    hard.last_normal_view = hard.view;
    issue(&f, &hard, false);
    free(memory);
    return 0;
}
