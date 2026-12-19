#include "config.h"

#include "internal.h"

#include "shapes.h"

#include <stdalign.h>
#include <string.h>

/* Only descriptor memory is copied. Lease pins protect span payloads.
 *
 * An operation's slab is a struct vsr_shape_operation, then batch_entries
 * entry records, then batch_entries client records (see src/shapes.h). Every
 * copy lands in a record at a fixed place, so no copy can run out of space:
 * a count above its cap is refused before anything is written past a record. */

/* Where the batch records of a slab are. The public arrays are contiguous,
 * because consumers index them, and each element's inline storage follows
 * its array at a fixed stride. */
struct slab {
    struct vsr_shape_operation *root;
    struct vsr_entry *entries;
    unsigned char *bodies;
    struct vsr_client_record *clients;
    unsigned char *spans;
    uint32_t capacity; /* batch_entries */
};

enum {
    BODY_STRIDE = sizeof(struct vsr_shape_entry) - sizeof(struct vsr_entry),
    SPANS_STRIDE =
        sizeof(struct vsr_shape_client) - sizeof(struct vsr_client_record)
};

/* Each inline body and span array starts aligned for what it holds. */
_Static_assert(sizeof(struct vsr_entry) %
                           alignof(struct vsr_shape_membership) ==
                       0 &&
                   BODY_STRIDE % alignof(struct vsr_shape_membership) == 0 &&
                   BODY_STRIDE % alignof(struct vsr_shape_blob) == 0 &&
                   BODY_STRIDE % alignof(struct vsr_check_epoch) == 0 &&
                   SPANS_STRIDE % alignof(struct vsr_span) == 0,
               "entry bodies and client spans are aligned");

static void slab_find(const struct vsr_operation *operation, struct slab *slab)
{
    slab->capacity = operation->batch_entries;
    slab->root = (void *)operation->memory;
    slab->entries = (void *)(operation->memory + sizeof(*slab->root));
    slab->bodies = (void *)(slab->entries + slab->capacity);
    slab->clients =
        (void *)(slab->bodies + (size_t)slab->capacity * BODY_STRIDE);
    slab->spans = (void *)(slab->clients + slab->capacity);
}

/* A blob's spans are copied into the array, which has room for the cap. */
static bool copy_blob(struct vsr_blob *target, struct vsr_span *spans,
                      const struct vsr_blob *source)
{
    *target = *source;
    if (source->count == 0) {
        target->spans = NULL;
        return true;
    }
    if (source->count > VSR_MAX_SPANS || source->spans == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < source->count; i++) {
        spans[i] = source->spans[i];
    }
    target->spans = spans;
    return true;
}

static bool copy_membership(struct vsr_shape_membership *target,
                            const struct vsr_membership *source)
{
    if (source == NULL || source->members == NULL || source->count == 0 ||
        source->count > VSR_MAX_MEMBERS) {
        return false;
    }
    target->membership = *source;
    memcpy(target->members, source->members,
           vsr_shape_members_size(source->count));
    target->membership.members = target->members;
    return true;
}

static bool copy_epoch(struct vsr_shape_epoch *target,
                       const struct vsr_epoch *source)
{
    if (source == NULL) {
        return false;
    }
    target->epoch = *source;
    if (!copy_membership(&target->current, source->current)) {
        return false;
    }
    target->epoch.current = &target->current.membership;
    target->epoch.previous = NULL;
    if (source->previous != NULL) {
        if (!copy_membership(&target->previous, source->previous)) {
            return false;
        }
        target->epoch.previous = &target->previous.membership;
    }
    return true;
}

static bool copy_checkpoint(struct vsr_shape_checkpoint *target,
                            const struct vsr_checkpoint *source)
{
    if (source == NULL) {
        return false;
    }
    target->checkpoint = *source;
    if (!copy_epoch(&target->epoch, source->epoch) ||
        !copy_blob(&target->checkpoint.manifest, target->manifest,
                   &source->manifest)) {
        return false;
    }
    target->checkpoint.epoch = &target->epoch.epoch;
    return true;
}

/* A checkpoint that may be absent: absent stays NULL. */
static bool copy_checkpoint_or_null(const struct vsr_checkpoint **pointer,
                                    struct vsr_shape_checkpoint *target,
                                    const struct vsr_checkpoint *source)
{
    *pointer = NULL;
    if (source == NULL) {
        return true;
    }
    if (!copy_checkpoint(target, source)) {
        return false;
    }
    *pointer = &target->checkpoint;
    return true;
}

static bool copy_entry(const struct slab *slab, uint32_t index,
                       const struct vsr_entry *source)
{
    struct vsr_entry *entry = &slab->entries[index];
    void *body = slab->bodies + (size_t)index * BODY_STRIDE;
    *entry = *source;
    switch (source->type) {
    case VSR_REQUEST_COMMAND: {
        struct vsr_shape_blob *command = body;
        if (source->body == NULL ||
            !copy_blob(&command->blob, command->spans, source->body)) {
            return false;
        }
        entry->body = &command->blob;
        return true;
    }
    case VSR_REQUEST_RECONFIGURE: {
        struct vsr_shape_membership *configuration = body;
        if (!copy_membership(configuration, source->body)) {
            return false;
        }
        entry->body = &configuration->membership;
        return true;
    }
    case VSR_REQUEST_CHECK_EPOCH: {
        struct vsr_check_epoch *check = body;
        if (source->body == NULL) {
            return false;
        }
        *check = *(const struct vsr_check_epoch *)source->body;
        entry->body = check;
        return true;
    }
    case VSR_REQUEST_NOOP:
        entry->body = NULL;
        return true;
    default:
        return false;
    }
}

/* batch is a copy of the source batch and still aims at its entries. */
static bool copy_entries(const struct slab *slab, struct vsr_entries *batch)
{
    const struct vsr_entry *source = batch->entries;
    if (batch->count == 0) {
        batch->entries = NULL;
        return true;
    }
    if (batch->count > slab->capacity || source == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < batch->count; i++) {
        if (!copy_entry(slab, i, &source[i])) {
            return false;
        }
    }
    batch->entries = slab->entries;
    return true;
}

/* state is a copy of the source state and still aims at its graph. */
static bool copy_log_state(const struct slab *slab, struct vsr_log_state *state,
                           struct vsr_shape_log *log)
{
    if (!copy_epoch(&log->epoch, state->epoch) ||
        !copy_checkpoint_or_null(&state->checkpoint, &log->checkpoint,
                                 state->checkpoint)) {
        return false;
    }
    state->epoch = &log->epoch.epoch;
    return copy_entries(slab, &state->entries);
}

static const void *copy_message(const struct slab *slab,
                                const struct vsr_message *source)
{
    struct vsr_shape_operation *root = slab->root;
    const void *body = source->body;
    root->send.message = *source;
    struct vsr_message *message = &root->send.message;
    message->body = NULL;
    switch (source->type) {
    case VSR_MSG_PREPARE_OK:
    case VSR_MSG_COMMIT:
    case VSR_MSG_EPOCH_STARTED:
        return message;
    case VSR_MSG_PREPARE:
    case VSR_MSG_START_VIEW_CHANGE:
    case VSR_MSG_DO_VIEW_CHANGE:
    case VSR_MSG_START_VIEW:
    case VSR_MSG_RECOVERY:
    case VSR_MSG_RECOVERY_RESPONSE:
    case VSR_MSG_GET_STATE:
    case VSR_MSG_GET_LOG:
    case VSR_MSG_NEW_STATE:
    case VSR_MSG_LOG:
    case VSR_MSG_STATE_UNAVAILABLE:
    case VSR_MSG_START_EPOCH:
    case VSR_MSG_NEW_EPOCH:
    case VSR_MSG_CHECKPOINT:
    case VSR_MSG_READ_PROBE:
    case VSR_MSG_READ_ACK:
    case VSR_MSG_RESTART_CALL:
    case VSR_MSG_RESTART_ANSWER:
        if (body == NULL) {
            return NULL;
        }
        break;
    default:
        return NULL;
    }
    switch (source->type) {
    case VSR_MSG_PREPARE: {
        struct vsr_prepare *prepare = &root->send.body.prepare;
        *prepare = *(const struct vsr_prepare *)body;
        message->body = prepare;
        return copy_entries(slab, &prepare->batch) ? message : NULL;
    }
    case VSR_MSG_START_VIEW: {
        struct vsr_log_state *state = &root->send.body.log.state;
        *state = *(const struct vsr_log_state *)body;
        message->body = state;
        return copy_log_state(slab, state, &root->send.body.log.log) ? message
                                                                     : NULL;
    }
    case VSR_MSG_DO_VIEW_CHANGE:
    case VSR_MSG_RECOVERY:
    case VSR_MSG_RECOVERY_RESPONSE: {
        struct vsr_recovery *recovery = &root->send.body.recovery.recovery;
        *recovery = *(const struct vsr_recovery *)body;
        message->body = recovery;
        if (recovery->state == NULL) {
            return message;
        }
        struct vsr_log_state *state = &root->send.body.recovery.state;
        *state = *recovery->state;
        recovery->state = state;
        return copy_log_state(slab, state, &root->send.body.recovery.log)
                   ? message
                   : NULL;
    }
    case VSR_MSG_GET_STATE:
    case VSR_MSG_GET_LOG:
        root->send.body.fetch = *(const struct vsr_fetch *)body;
        message->body = &root->send.body.fetch;
        return message;
    case VSR_MSG_NEW_STATE:
    case VSR_MSG_LOG:
    case VSR_MSG_STATE_UNAVAILABLE: {
        struct vsr_state_chunk *chunk = &root->send.body.chunk.chunk;
        *chunk = *(const struct vsr_state_chunk *)body;
        message->body = chunk;
        return copy_log_state(slab, &chunk->state, &root->send.body.chunk.log)
                   ? message
                   : NULL;
    }
    case VSR_MSG_RESTART_CALL: {
        struct vsr_restart_call *call = &root->send.body.restart_call.call;
        struct vsr_shape_epoch *epoch = &root->send.body.restart_call.epoch;
        *call = *(const struct vsr_restart_call *)body;
        message->body = call;
        if (!copy_epoch(epoch, call->epoch)) {
            return NULL;
        }
        call->epoch = &epoch->epoch;
        return message;
    }
    case VSR_MSG_RESTART_ANSWER: {
        struct vsr_restart_answer *answer =
            &root->send.body.restart_answer.answer;
        *answer = *(const struct vsr_restart_answer *)body;
        message->body = answer;
        if (answer->state == NULL) {
            return message;
        }
        struct vsr_log_state *state = &root->send.body.restart_answer.state;
        *state = *answer->state;
        answer->state = state;
        return copy_log_state(slab, state, &root->send.body.restart_answer.log)
                   ? message
                   : NULL;
    }
    case VSR_MSG_START_EPOCH:
    case VSR_MSG_NEW_EPOCH:
        message->body = &root->send.body.epoch.epoch;
        return copy_epoch(&root->send.body.epoch, body) ? message : NULL;
    case VSR_MSG_CHECKPOINT:
        message->body = &root->send.body.checkpoint.checkpoint;
        return copy_checkpoint(&root->send.body.checkpoint, body) ? message
                                                                  : NULL;
    default: /* START_VIEW_CHANGE, READ_PROBE, READ_ACK */
        root->send.body.nonce = *(const struct vsr_nonce *)body;
        message->body = &root->send.body.nonce;
        return message;
    }
}

static bool copy_change(const struct slab *slab, struct vsr_change *change)
{
    struct vsr_shape_operation *root = slab->root;
    const void *source = change->data;
    switch (change->type) {
    case VSR_STORE_APPEND: {
        struct vsr_entries batch = {source, change->count, 0};
        if (!copy_entries(slab, &batch)) {
            return false;
        }
        change->data = batch.entries;
        return true;
    }
    case VSR_STORE_CLIENTS: {
        const struct vsr_client_record *records = source;
        if (change->count == 0 || change->count > slab->capacity ||
            records == NULL) {
            return false;
        }
        for (uint32_t i = 0; i < change->count; i++) {
            struct vsr_span *spans =
                (void *)(slab->spans + (size_t)i * SPANS_STRIDE);
            slab->clients[i] = records[i];
            if (!copy_blob(&slab->clients[i].result.data, spans,
                           &records[i].result.data)) {
                return false;
            }
        }
        change->data = slab->clients;
        return true;
    }
    case VSR_STORE_HARD_STATE:
        if (source == NULL) {
            return false;
        }
        root->store.hard = *(const struct vsr_hard_state *)source;
        if (!copy_epoch(&root->store.hard_epoch, root->store.hard.epoch)) {
            return false;
        }
        root->store.hard.epoch = &root->store.hard_epoch.epoch;
        change->data = &root->store.hard;
        return true;
    case VSR_STORE_PUBLISH_CHECKPOINT:
    case VSR_STORE_RESTORE_CHECKPOINT:
        if (change->type == VSR_STORE_RESTORE_CHECKPOINT) {
            if (change->first != 0 ||
                change->count != (source != NULL ? 1u : 0u)) {
                return false;
            }
            if (source == NULL) {
                return true;
            }
        }
        if (!copy_checkpoint(&root->store.checkpoint, source)) {
            return false;
        }
        change->data = &root->store.checkpoint.checkpoint;
        return true;
    case VSR_STORE_IDENTITY:
        if (source == NULL) {
            return false;
        }
        root->store.identity = *(const struct vsr_store_identity *)source;
        change->data = &root->store.identity;
        return true;
    case VSR_STORE_TRUNCATE:
    case VSR_STORE_TRIM:
        change->data = NULL;
        return true;
    default:
        return false;
    }
}

static const void *copy_store(const struct slab *slab,
                              const struct vsr_store *source)
{
    struct vsr_shape_operation *root = slab->root;
    if (source->count == 0 || source->count > VSR_MAX_STORE_CHANGES ||
        source->changes == NULL) {
        return NULL;
    }
    root->store.store = *source;
    uint32_t seen = 0;
    for (uint32_t i = 0; i < source->count; i++) {
        struct vsr_change *change = &root->store.changes[i];
        *change = source->changes[i];
        if (change->type > VSR_STORE_IDENTITY) {
            return NULL;
        }
        /* An internal transaction uses each change type once, and a
         * publication or restoration share one checkpoint record. */
        uint32_t key = change->type == VSR_STORE_RESTORE_CHECKPOINT
                           ? VSR_STORE_PUBLISH_CHECKPOINT
                           : change->type;
        uint32_t bit = UINT32_C(1) << key;
        if ((seen & bit) != 0 || !copy_change(slab, change)) {
            return NULL;
        }
        seen |= bit;
    }
    root->store.store.changes = root->store.changes;
    return &root->store.store;
}

static const void *copy_operation(const struct slab *slab, uint32_t type,
                                  const void *data)
{
    struct vsr_shape_operation *root = slab->root;
    switch (type) {
    case VSR_OP_SEND:
        return copy_message(slab, data);
    case VSR_OP_REPLY: {
        const struct vsr_reply *source = data;
        struct vsr_reply *reply = &root->reply.reply;
        *reply = *source;
        reply->membership = NULL;
        if (source->membership != NULL) {
            if (!copy_membership(&root->reply.membership, source->membership)) {
                return NULL;
            }
            reply->membership = &root->reply.membership.membership;
        }
        return copy_blob(&reply->result.data, root->reply.spans,
                         &source->result.data)
                   ? reply
                   : NULL;
    }
    case VSR_OP_LOAD:
        root->read = *(const struct vsr_store_read *)data;
        return &root->read;
    case VSR_OP_STORE:
        return copy_store(slab, data);
    case VSR_OP_APPLY:
        root->apply = *(const struct vsr_apply *)data;
        return copy_entries(slab, &root->apply.batch) ? &root->apply : NULL;
    case VSR_OP_READ_READY:
        root->fence = *(const struct vsr_read_fence *)data;
        return &root->fence;
    case VSR_OP_SNAPSHOT_CAPTURE:
    case VSR_OP_SNAPSHOT_FETCH:
    case VSR_OP_SNAPSHOT_SYNC:
    case VSR_OP_SNAPSHOT_INSTALL:
    case VSR_OP_SNAPSHOT_DROP: {
        root->snapshot.task = *(const struct vsr_snapshot_task *)data;
        struct vsr_snapshot_task *task = &root->snapshot.task;
        const struct vsr_checkpoint *checkpoint = task->checkpoint;
        const struct vsr_checkpoint *basis = task->basis;
        return copy_checkpoint_or_null(
                   &task->checkpoint, &root->snapshot.checkpoint, checkpoint) &&
                       copy_checkpoint_or_null(&task->basis,
                                               &root->snapshot.basis, basis)
                   ? task
                   : NULL;
    }
    case VSR_OP_SYNC:
    case VSR_OP_RECLAIM:
    case VSR_OP_RELEASE:
    default:
        return NULL;
    }
}

int vsr_operation_copy(struct vsr_operation *operation, const void *data)
{
    if (operation == NULL || operation->state != VSR_SLOT_BUILDING) {
        return VSR_EINVAL;
    }
    if (data == NULL) {
        if (operation->output.type != VSR_OP_SYNC &&
            operation->output.type != VSR_OP_RECLAIM) {
            return VSR_EINVAL;
        }
        operation->output.data = NULL;
        return VSR_OK;
    }
    struct slab slab;
    slab_find(operation, &slab);
    const void *copy = copy_operation(&slab, operation->output.type, data);
    if (copy == NULL) {
        return VSR_ELIMIT;
    }
    operation->output.data = copy;
    return VSR_OK;
}
