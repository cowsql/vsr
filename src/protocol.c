#include "config.h"

#include "protocol.h"

#include "checked.h"
#include "checkpoint.h"
#include "epochs.h"
#include "extension.h"
#include "transition.h"

#include <stdalign.h>
#include <string.h>

/* No state here grows with the durable history. The store is the log and client
 * index; these arrays are bounded working sets and completion scoreboards. */
enum {
    BOOT_LOAD,
    BOOT_LOADING,
    BOOT_CREATE,
    BOOT_PERSIST,
    BOOT_INSTALL,
    BOOT_INSTALLING,
    BOOT_READY,
    BOOT_RECOVER
};

struct protocol_plan {
    size_t size, alignment, log, clients, routes;
    size_t transactions, batch, results, extension, extension_size;
};

static bool slice(struct protocol_plan *p, size_t n, size_t size, size_t *at)
{
    size_t pad = (p->alignment - p->size % p->alignment) % p->alignment;
    size_t bytes;
    return vsr_size_add(p->size, pad, at) && vsr_size_mul(n, size, &bytes) &&
           vsr_size_add(*at, bytes, &p->size);
}

static bool plan(const struct vsr_options *o, struct protocol_plan *p)
{
    memset(p, 0, sizeof(*p));
    p->alignment = o->cache_line_bytes == 0 ? 64 : o->cache_line_bytes;
    if (p->alignment < alignof(max_align_t))
        p->alignment = alignof(max_align_t);
    p->size = sizeof(struct vsr_protocol);
    size_t extension_alignment;
    if (vsr_extension_size(o, &p->extension_size, &extension_alignment) !=
        VSR_OK)
        return false;
    if (extension_alignment > p->alignment)
        p->alignment = extension_alignment;
    return o->limits.operations != UINT32_MAX &&
           slice(p, o->limits.log_cache_entries, sizeof(struct vsr_log_slot),
                 &p->log) &&
           slice(p, o->limits.client_cache_entries,
                 sizeof(struct vsr_client_slot), &p->clients) &&
           slice(p, o->limits.pending_requests, sizeof(struct vsr_route),
                 &p->routes) &&
           slice(p, (size_t)o->limits.operations + 1,
                 sizeof(struct vsr_transaction), &p->transactions) &&
           slice(p, o->limits.batch_entries, sizeof(struct vsr_entry),
                 &p->batch) &&
           slice(p, o->limits.batch_entries, sizeof(struct vsr_client_record),
                 &p->results) &&
           slice(p, 1, p->extension_size, &p->extension);
}

int vsr_protocol_size(const struct vsr_options *o, size_t *size,
                      size_t *alignment)
{
    struct protocol_plan p;
    if (!plan(o, &p))
        return VSR_ELIMIT;
    *size = p.size;
    *alignment = p.alignment;
    return VSR_OK;
}

void vsr_protocol_history_changed(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->history_generation == UINT64_MAX) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return;
    }
    p->history_generation++;
    memset(p->clients, 0,
           (size_t)v->options.limits.client_cache_entries *
               sizeof(*p->clients));
}

void vsr_protocol_rebase_begin(struct vsr *v, uint64_t sequence, uint64_t end,
                               const struct vsr_hard_state *hard)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (!v->previous_history.frozen) {
        v->previous_history = (struct vsr_history_status){
            .committed = v->status.committed,
            .applied = v->status.applied,
            .survived = p->survived,
            .restart = VSR_VIEW_RESTART(p->last_normal_view),
            .frozen = true,
        };
    }
    p->rebase_sequence = sequence;
    p->hard_sequence = sequence;
    p->hard_dirty = false;
    p->written_end = p->log_end = end;
    p->desired_commit = hard->committed;
    p->survived = hard->survived;
    p->origin = hard->origin;
    p->partial = hard->partial;
    p->proposed_boundary = 0;
    p->move_end = 0;
    p->replay = false;
    p->replay_through = 0;
    vsr_protocol_history_changed(v);
}

/* The vote and the report both belong to the installed, safe history. */
void vsr_protocol_history_installed(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (v->previous_history.frozen && !p->partial &&
        VSR_VIEW_RESTART(p->last_normal_view) > v->previous_history.restart)
        v->previous_history.frozen = false;
}

void vsr_protocol_configuration(struct vsr *v, const struct vsr_epoch *epoch)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->current.epoch != epoch->current->epoch) {
        p->proposed_boundary = 0;
        vsr_protocol_history_changed(v);
    }
    p->current = *epoch->current;
    memmove(p->current_members, epoch->current->members,
            vsr_shape_members_size(p->current.count));
    p->current.members = p->current_members;
    p->epoch = *epoch;
    p->epoch.current = &p->current;
    if (epoch->previous != NULL) {
        p->previous = *epoch->previous;
        memmove(p->previous_members, epoch->previous->members,
                vsr_shape_members_size(p->previous.count));
        p->previous.members = p->previous_members;
        p->epoch.previous = &p->previous;
    }
    p->self = vsr_member_index(&p->current, v->options.replica);
    v->status.configuration = &p->epoch;
    v->status.epoch = p->current.epoch;
    v->status.transition_op = p->epoch.boundary;
    v->status.primary = vsr_primary(&p->current, v->status.view);
    /* Indexes into the previous membership end with it. An outstanding log
     * load still fills the cache, but no longer moves the cursor. */
    p->peer_cursor = 0;
    p->load_peer = VSR_INDEX_NONE;
    memset(p->peers, 0, sizeof(p->peers));
    for (uint32_t i = 0; i < p->current.count; ++i) {
        p->peers[i].id = p->current.members[i].id;
        p->peers[i].heartbeat = true;
        p->peers[i].retry_at = VSR_NO_DEADLINE;
    }
    vsr_changed(v);
}

void vsr_protocol_init(struct vsr *v, void *memory, size_t size)
{
    (void)size;
    struct protocol_plan a;
    if (!plan(&v->options, &a))
        return;
    struct vsr_protocol *p = memory;
    unsigned char *b = memory;
    p->log = (void *)(b + a.log);
    p->clients = (void *)(b + a.clients);
    p->routes = (void *)(b + a.routes);
    p->transactions = (void *)(b + a.transactions);
    p->batch = (void *)(b + a.batch);
    p->results = (void *)(b + a.results);
    p->transaction_capacity = v->options.limits.operations + 1u;
    p->boot = BOOT_LOAD;
    p->next_sequence = p->log_begin = p->readable_begin = p->log_end =
        p->written_end = p->stable_end = 1;
    p->results_lease = VSR_INDEX_NONE;
    p->heartbeat_at = p->election_at = p->retry_at = p->append_at =
        VSR_NO_DEADLINE;
    p->entry_room = p->client_room = UINT64_MAX;
    p->room_since = p->quorum_since = VSR_NO_DEADLINE;
    for (uint32_t i = 0; i < v->options.limits.log_cache_entries; ++i)
        p->log[i].lease = VSR_INDEX_NONE;
    for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i) {
        p->routes[i].lease = p->routes[i].result_lease = VSR_INDEX_NONE;
    }
    const struct vsr_epoch epoch = {v->options.seed, NULL, 0, VSR_EPOCH_STEADY,
                                    0};
    vsr_protocol_configuration(v, &epoch);
    /* A replica absent from its seed warms as a learner. RECOVER may name
     * the role to resume with when no store survives; a persisted role
     * replaces it once loaded, and a witness maintains no application state. */
    v->status.role =
        p->self != VSR_INDEX_NONE ? p->current.members[p->self].role
        : v->options.join_role != VSR_MEMBER_NONE ? v->options.join_role
                                                  : VSR_MEMBER_WITNESS;
    vsr_extension_init(v, b + a.extension, a.extension_size);
}

uint64_t vsr_protocol_available_bytes(const struct vsr *v)
{
    return v->options.limits.pinned_payload_bytes - v->payload_bytes -
           v->reserved_bytes;
}

bool vsr_protocol_emit(struct vsr *v, uint32_t type, uint64_t arg, uint64_t tag,
                       const void *data, const uint32_t *leases, uint32_t count,
                       uint64_t completion_bytes)
{
    struct vsr_operation *op =
        vsr_operation_acquire(v, type, arg, tag, completion_bytes);
    if (op == NULL)
        return false;
    if (vsr_operation_copy(op, data) != VSR_OK) {
        vsr_operation_abort(v, op);
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!vsr_operation_hold(v, op, leases[i])) {
            vsr_operation_abort(v, op);
            return false;
        }
    }
    vsr_operation_publish(v, op);
    return true;
}

bool vsr_protocol_send(struct vsr *v, uint64_t peer, uint32_t type,
                       uint64_t number, const void *body, uint32_t lease)
{
    struct vsr_message message = {v->options.cluster,
                                  v->status.epoch,
                                  v->status.view,
                                  v->options.replica,
                                  type,
                                  0,
                                  number,
                                  body};
    return vsr_protocol_emit(v, VSR_OP_SEND, peer, VSR_TAG_SEND, &message,
                             &lease, 1, 0);
}

void vsr_protocol_hard(struct vsr *v, struct vsr_hard_state *h)
{
    struct vsr_protocol *p = vsr_protocol(v);
    uint32_t state = VSR_HARD_NORMAL;
    switch (v->status.state) {
    case VSR_STATE_VIEW_CHANGE:
        state = VSR_HARD_VIEW_CHANGE;
        break;
    case VSR_STATE_RECOVERING:
    case VSR_STATE_WARMING:
        state = VSR_HARD_RECOVERING;
        break;
    case VSR_STATE_TRANSITIONING:
        state = VSR_HARD_TRANSITIONING;
        break;
    case VSR_STATE_RETIRED:
        state = VSR_HARD_RETIRED;
        break;
    default:
        break;
    }
    *h = (struct vsr_hard_state){
        .view = v->status.view,
        .last_normal_view = p->last_normal_view,
        .committed = p->desired_commit,
        .promised = p->promised,
        .survived = p->survived,
        .epoch = &p->epoch,
        .state = state,
        .role = v->status.role,
        .recovery_owed = vsr_transition_recovery_owed(v),
        .origin = p->origin,
        .partial = p->partial,
    };
    /* What memory doesn't have yet of the records already issued: without it
     * this one would undo them (decisions/hard-state-continues-the-last). */
    vsr_transition_issued(v, h);
    vsr_epochs_issued(v, h);
    vsr_checkpoint_issued(v, h);
}

struct vsr_log_slot *vsr_protocol_log_find(const struct vsr *v, uint64_t op)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    struct vsr_log_slot *s =
        &p->log[(op - 1u) % v->options.limits.log_cache_entries];
    return s->used && s->entry.op == op ? s : NULL;
}

static void log_release(struct vsr *v, struct vsr_log_slot *s)
{
    if (!s->used)
        return;
    vsr_lease_release(v, s->lease);
    s->lease = VSR_INDEX_NONE;
    s->used = false;
}

bool vsr_protocol_relieve_pressure(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    for (uint32_t i = 0; i < v->options.limits.log_cache_entries; ++i) {
        struct vsr_log_slot *slot = &p->log[i];
        if (slot->used && slot->sequence != 0 &&
            slot->sequence <= v->status.stored_sequence) {
            log_release(v, slot);
            return true;
        }
    }
    return false;
}

bool vsr_protocol_log_put(struct vsr *v, const struct vsr_entry *entry,
                          uint32_t lease, uint64_t sequence)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_log_slot *s =
        &p->log[(entry->op - 1u) % v->options.limits.log_cache_entries];
    if (s->used) {
        if (s->entry.op == entry->op) {
            if (!vsr_entry_equal(&s->entry, entry))
                vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
            return v->status.failure.code == VSR_FAILURE_NONE;
        }
        if (s->sequence == 0 || s->sequence > v->status.stored_sequence)
            return false;
        log_release(v, s);
    }
    if (!vsr_lease_retain(v, lease))
        return false;
    s->entry = *entry;
    s->sequence = sequence;
    s->lease = lease;
    s->used = true;
    s->new_client = false;
    if (entry->type == VSR_REQUEST_RECONFIGURE &&
        entry->epoch == v->status.epoch)
        p->proposed_boundary = entry->op;
    return true;
}

void vsr_protocol_log_clear(struct vsr *v, uint64_t first)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->proposed_boundary >= first)
        p->proposed_boundary = 0;
    /* Entries from first on are replaced, so at the log's end already. */
    if (p->move_end > first)
        p->move_end = first;
    for (uint32_t i = 0; i < v->options.limits.log_cache_entries; ++i)
        if (p->log[i].used && p->log[i].entry.op >= first)
            log_release(v, &p->log[i]);
}

static struct vsr_client_slot *client_slot(struct vsr *v, struct vsr_id id)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_client_slot *oldest = &p->clients[0];
    for (uint32_t i = 0; i < v->options.limits.client_cache_entries; ++i) {
        struct vsr_client_slot *s = &p->clients[i];
        if (vsr_id_equal(s->id, id))
            return s;
        if (s->stamp < oldest->stamp)
            oldest = s;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->id = id;
    return oldest;
}

static void remember(struct vsr *v, struct vsr_request_id id, uint64_t op,
                     bool completed)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_client_slot *s = client_slot(v, id.client);
    if (p->cache_stamp == UINT64_MAX) {
        for (uint32_t i = 0; i < v->options.limits.client_cache_entries; ++i)
            p->clients[i].stamp = 0;
        p->cache_stamp = 0;
    }
    ++p->cache_stamp;
    s->stamp = p->cache_stamp;
    if (s->request < id.number) {
        s->request = id.number;
        s->request_op = op;
    }
    if (completed && s->completed < id.number) {
        s->completed = id.number;
        s->completed_op = op;
    }
}

static void route_release(struct vsr *v, struct vsr_route *r)
{
    vsr_lease_release(v, r->lease);
    vsr_lease_release(v, r->result_lease);
    memset(r, 0, sizeof(*r));
    r->lease = r->result_lease = VSR_INDEX_NONE;
}

static void route_reply(struct vsr_route *r, uint32_t status)
{
    r->reply = status;
    r->state = VSR_ROUTE_REPLY;
}

static bool send_reply(struct vsr *v, struct vsr_route *r)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_reply reply;
    memset(&reply, 0, sizeof(reply));
    reply.request = r->request.id;
    reply.op = r->op;
    reply.view = v->status.view;
    reply.primary = v->status.primary;
    reply.membership = &p->current;
    reply.status = r->reply;
    if (r->executed) {
        reply.flags = VSR_REPLY_EXECUTED;
        reply.result = r->completed.result;
    }
    if (r->query) {
        reply.request.number = r->latest;
        reply.op = r->latest_op;
    }
    uint32_t leases[] = {r->lease, r->result_lease};
    if (!vsr_protocol_emit(v, VSR_OP_REPLY, r->route, VSR_TAG_REPLY, &reply,
                           leases, 2, 0))
        return false;
    route_release(v, r);
    return true;
}

void vsr_protocol_normal(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    p->boot = BOOT_READY;
    /* A round that began before this replica learned a later epoch can end
     * while the fence of the old one is on its way to the store. The old epoch
     * is over here: entering the next one resets what the round left. */
    if (vsr_epochs_waiting(v))
        return;
    v->status.state = VSR_STATE_NORMAL;
    p->last_normal_view = v->status.view;
    vsr_protocol_history_installed(v);
    v->status.primary = vsr_primary(&p->current, v->status.view);
    p->heartbeat_at = vsr_after(v, v->options.heartbeat_ns);
    p->election_at = vsr_after(v, v->options.view_timeout_ns);
    p->cut_until = 0;
    for (uint32_t i = 0; i < p->current.count; ++i) {
        p->peers[i].prepared = 0;
        p->peers[i].sent = 0;
        p->peers[i].commit_sent = 0;
        p->peers[i].sending = false;
        p->peers[i].heartbeat = true;
        p->peers[i].retry_at = vsr_after(v, v->options.retry_ns);
    }
    if (p->self != VSR_INDEX_NONE)
        p->peers[p->self].prepared = p->stable_end - 1;
    vsr_extension_normal(v);
    vsr_changed(v);
}

static bool boot_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->boot == BOOT_LOAD) {
        uint64_t bytes = v->options.limits.manifest_bytes;
        struct vsr_store_read read = {0, 0, 0, {0, 0}, bytes, VSR_LOAD_RECOVERY,
                                      1};
        if (!vsr_protocol_emit(v, VSR_OP_LOAD, 0, VSR_TAG_BOOT, &read, NULL, 0,
                               bytes))
            return false;
        p->boot = BOOT_LOADING;
        return true;
    }
    if (p->boot == BOOT_PERSIST && p->hard_sequence != 0 &&
        p->safe_sequence >= p->hard_sequence) {
        p->boot =
            v->status.role == VSR_MEMBER_WITNESS ? BOOT_READY : BOOT_INSTALL;
        if (p->boot == BOOT_READY)
            vsr_protocol_normal(v);
        return true;
    }
    if (p->boot == BOOT_INSTALL) {
        struct vsr_snapshot_task task = {0, 0, 0, NULL, NULL};
        if (!vsr_protocol_emit(v, VSR_OP_SNAPSHOT_INSTALL, 0, VSR_TAG_INSTALL,
                               &task, NULL, 0, 0))
            return false;
        p->boot = BOOT_INSTALLING;
        p->application_busy = true;
        return true;
    }
    return false;
}

static struct vsr_transaction *transaction(struct vsr_protocol *p,
                                           uint64_t sequence)
{
    return &p->transactions[sequence % p->transaction_capacity];
}

static void advance_transactions(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    for (;;) {
        struct vsr_transaction *t =
            transaction(p, v->status.stored_sequence + 1);
        if (t->sequence != v->status.stored_sequence + 1 || !t->completed)
            break;
        v->status.stored_sequence++;
        if (t->sequence == p->rebase_sequence || t->begin > p->readable_begin)
            p->readable_begin = t->begin;
        if (t->clients_through > p->clients_stored) {
            p->clients_stored = t->clients_through;
            p->clients_sequence = t->sequence;
        }
    }
    v->status.durable_sequence = p->sync_completed < v->status.stored_sequence
                                     ? p->sync_completed
                                     : v->status.stored_sequence;
    uint64_t safe = v->options.durability == VSR_DURABLE
                        ? v->status.durable_sequence
                        : v->status.stored_sequence;
    while (p->safe_sequence < safe) {
        struct vsr_transaction *t = transaction(p, p->safe_sequence + 1);
        if (t->flush && t->sequence > v->status.durable_sequence)
            break;
        ++p->safe_sequence;
        p->stable_end = t->append_end;
        if (t->sequence == p->rebase_sequence) {
            p->stable_commit = p->notified_commit = p->clients_stored =
                t->committed;
            p->clients_sequence = t->sequence;
            if (v->status.applied > t->committed) {
                v->status.applied = t->committed;
                p->applied_view = 0;
            }
        } else if (t->committed > p->stable_commit) {
            p->stable_commit = t->committed;
        }
        memset(t, 0, sizeof(*t));
    }
    v->status.committed = p->stable_commit;
    if (p->self != VSR_INDEX_NONE && v->status.state == VSR_STATE_NORMAL)
        p->peers[p->self].prepared = p->stable_end - 1;
}

/* Every STORE of a hard state passes here, and so does the recovered one. */
static void hard_issue(struct vsr *v, const struct vsr_hard_state *hard,
                       struct vsr_transaction *t)
{
    struct vsr_protocol *p = vsr_protocol(v);
    const struct vsr_hard_state *last = &p->hard_issued;
    if (t != NULL && v->options.durability == VSR_REPLICATED) {
        const struct vsr_epoch *epoch = hard->epoch;
        const bool same_epoch =
            last->epoch != NULL &&
            last->epoch->current->epoch == epoch->current->epoch;
        const bool first_boundary =
            epoch->current->epoch != 0 && hard->committed >= epoch->boundary &&
            (!same_epoch || last->committed < epoch->boundary);
        const bool installed =
            epoch->phase == VSR_EPOCH_INSTALLED &&
            (!same_epoch || last->epoch->phase == VSR_EPOCH_TRANSFERRING);
        t->flush = hard->promised > last->promised ||
                   VSR_VIEW_RESTART(hard->last_normal_view) >
                       VSR_VIEW_RESTART(last->last_normal_view) ||
                   first_boundary || installed;
        if (t->flush)
            p->flush_sequence = t->sequence;
    }
    vsr_epoch_copy(&p->hard_epoch, hard->epoch);
    p->hard_issued = *hard;
    p->hard_issued.epoch = &p->hard_epoch.epoch;
}

/* The hard state of a STORE that leaves the log at end, its commitment within
 * that log; false when the last one issued says the same. */
static bool hard_next(struct vsr *v, uint64_t end, struct vsr_hard_state *hard)
{
    const struct vsr_hard_state *last = &vsr_protocol(v)->hard_issued;
    vsr_protocol_hard(v, hard);
    if (hard->committed >= end)
        hard->committed = end - 1;
    return hard->view != last->view ||
           hard->last_normal_view != last->last_normal_view ||
           hard->committed != last->committed || hard->state != last->state ||
           hard->role != last->role ||
           hard->recovery_owed != last->recovery_owed ||
           hard->promised != last->promised ||
           hard->survived != last->survived || hard->origin != last->origin ||
           hard->partial != last->partial ||
           !vsr_epoch_equal(hard->epoch, last->epoch);
}

/* An emitted STORE uses count of the room the host reported, or all of it: a
 * transfer doesn't ask, and the host may have lowered its number meanwhile. */
static void take_room(uint64_t *room, uint64_t count)
{
    if (*room != UINT64_MAX)
        *room -= count < *room ? count : *room;
}

/* Entries accepted and not yet emitted whose client is new to the store. */
static uint32_t new_clients(const struct vsr *v, uint64_t first, uint64_t end)
{
    uint32_t count = 0;
    for (uint64_t n = first; n < end; ++n) {
        const struct vsr_log_slot *s = vsr_protocol_log_find(v, n);
        if (s != NULL && s->new_client)
            ++count;
    }
    return count;
}

static uint64_t entries_left(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const uint64_t accepted = p->log_end - p->written_end;
    if (p->entry_room == UINT64_MAX)
        return UINT64_MAX;
    return p->entry_room > accepted ? p->entry_room - accepted : 0;
}

bool vsr_protocol_entry_room(const struct vsr *v, uint32_t count)
{
    return entries_left(v) >= count;
}

bool vsr_protocol_short(const struct vsr *v)
{
    return !vsr_protocol_entry_room(v, 1);
}

static bool another_client(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->client_room == UINT64_MAX ||
           p->client_room > new_clients(v, p->written_end, p->log_end);
}

bool vsr_protocol_cut(const struct vsr *v)
{
    return v->now < vsr_protocol_const(v)->cut_until;
}

/* The command bytes an entry adds to a batch's message_bytes. */
static uint64_t entry_payload(const struct vsr_entry *entry)
{
    return entry->type == VSR_REQUEST_COMMAND
               ? ((const struct vsr_blob *)entry->body)->size
               : 0;
}

/* The entries the appending STORE from written_end can carry: consecutive and
 * cached, within the batch and message limits. */
static uint32_t append_count(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    uint32_t count = 0;
    uint64_t bytes = 0;
    while (p->written_end + count < p->log_end &&
           count < v->options.limits.batch_entries) {
        const struct vsr_log_slot *s =
            vsr_protocol_log_find(v, p->written_end + count);
        if (s == NULL)
            break;
        uint64_t payload = entry_payload(&s->entry);
        if (payload > v->options.limits.message_bytes - bytes)
            break;
        bytes += payload;
        count++;
    }
    return count;
}

static bool store_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    bool append = p->written_end < p->log_end;
    bool results = p->results_pending && p->results_sequence == 0;
    struct vsr_hard_state hard;
    if (p->hard_dirty && !p->identity_pending && !append &&
        !hard_next(v, p->written_end, &hard)) {
        /* One whose commitment waits for the log stays pending. */
        p->hard_dirty = hard.committed < p->desired_commit;
        if (!p->hard_dirty)
            return true;
        if (!results)
            return false;
    }
    if (!p->identity_pending && !p->hard_dirty && !append && !results)
        return false;
    /* An APPEND alone waits for the batch delay while every pending entry
     * fits in it and a full batch has not come. */
    const uint32_t batch = append ? append_count(v) : 0;
    if (append && !p->identity_pending && !p->hard_dirty && !results &&
        batch == p->log_end - p->written_end &&
        batch < v->options.limits.batch_entries &&
        p->append_at != VSR_NO_DEADLINE && v->now < p->append_at)
        return false;
    if (p->next_sequence == UINT64_MAX) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return true;
    }
    struct vsr_transaction *t = transaction(p, p->next_sequence);
    if (t->sequence != 0)
        return false;
    struct vsr_operation *op =
        vsr_operation_acquire(v, VSR_OP_STORE, 0, VSR_TAG_STORE, 0);
    if (op == NULL)
        return false;
    struct vsr_change changes[VSR_MAX_STORE_CHANGES];
    uint32_t count = 0, appended = 0;
    struct vsr_store_identity identity = {
        v->options.cluster, v->options.replica, v->options.durability, 0};
    if (p->identity_pending)
        changes[count++] =
            (struct vsr_change){VSR_STORE_IDENTITY, 1, 0, &identity};
    while (appended < batch) {
        struct vsr_log_slot *s =
            vsr_protocol_log_find(v, p->written_end + appended);
        if (!vsr_operation_hold(v, op, s->lease))
            break;
        p->batch[appended++] = s->entry;
    }
    if (append && appended == 0) {
        vsr_operation_abort(v, op);
        return false;
    }
    if (appended != 0)
        changes[count++] = (struct vsr_change){VSR_STORE_APPEND, appended,
                                               p->written_end, p->batch};
    if (results) {
        if (!vsr_operation_hold(v, op, p->results_lease)) {
            vsr_operation_abort(v, op);
            return false;
        }
        changes[count++] = (struct vsr_change){VSR_STORE_CLIENTS,
                                               p->results_count, 0, p->results};
    }
    const bool hard_pending = p->hard_dirty || p->identity_pending;
    const bool hard_changed =
        hard_pending &&
        (hard_next(v, p->written_end + appended, &hard) || p->identity_pending);
    if (hard_changed)
        changes[count++] =
            (struct vsr_change){VSR_STORE_HARD_STATE, 1, 0, &hard};
    struct vsr_store store = {p->next_sequence, changes, count, 0};
    if (vsr_operation_copy(op, &store) != VSR_OK) {
        vsr_operation_abort(v, op);
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return true;
    }
    *t = (struct vsr_transaction){p->next_sequence,
                                  p->written_end + appended,
                                  hard_changed ? hard.committed : 0,
                                  results ? p->results_through : 0,
                                  0,
                                  v->now,
                                  false,
                                  false,
                                  false};
    for (uint32_t i = 0; i < appended; ++i)
        vsr_protocol_log_find(v, p->written_end + i)->sequence =
            p->next_sequence;
    if (appended != 0)
        p->entry_sequence = p->next_sequence;
    take_room(&p->entry_room, appended);
    take_room(&p->client_room,
              new_clients(v, p->written_end, p->written_end + appended));
    p->written_end += appended;
    if (p->written_end == p->log_end)
        p->append_at = VSR_NO_DEADLINE;
    if (results)
        p->results_sequence = p->next_sequence;
    if (hard_changed) {
        p->hard_sequence = p->next_sequence;
        hard_issue(v, &hard, t);
    }
    if (hard_pending)
        p->hard_dirty = hard.committed < p->desired_commit;
    p->identity_pending = false;
    p->next_sequence++;
    if (p->boot == BOOT_CREATE)
        p->boot = BOOT_PERSIST;
    vsr_operation_publish(v, op);
    return true;
}

static bool sync_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    uint64_t through = v->options.durability == VSR_DURABLE
                           ? p->next_sequence - 1
                           : p->flush_sequence;
    if (p->sync_busy || p->sync_requested >= through)
        return false;
    if (!vsr_protocol_emit(v, VSR_OP_SYNC, through, VSR_TAG_SYNC, NULL, NULL, 0,
                           0))
        return false;
    p->sync_busy = true;
    p->sync_requested = through;
    return true;
}

/* The LOAD of [first, end) that could be issued now, shortened to what the
 * cache and the payload budget take; false when there is none. */
static bool log_read(const struct vsr *v, uint64_t first, uint64_t end,
                     struct vsr_store_read *read)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    /* Every LOAD names stored_sequence, so it may only address the range that
     * revision retains; a compacted prefix is expected absence, never fatal. */
    if (p->log_loading || p->rebase_sequence != 0 || first >= end ||
        first < p->readable_begin || first >= p->written_end)
        return false;
    uint64_t bytes = vsr_protocol_available_bytes(v);
    if (bytes < v->options.limits.command_bytes)
        return false;
    if (bytes > v->options.limits.message_bytes)
        bytes = v->options.limits.message_bytes;
    uint32_t count = v->options.limits.batch_entries;
    if (end - first < count)
        count = (uint32_t)(end - first);
    /* Modulo cache placement must never replace an unstored append. */
    for (uint32_t i = 0; i < count; ++i) {
        const struct vsr_log_slot *s =
            &p->log[(first + i - 1) % v->options.limits.log_cache_entries];
        if (s->used && s->entry.op != first + i &&
            (s->sequence == 0 || s->sequence > v->status.stored_sequence)) {
            count = i;
            break;
        }
    }
    if (count == 0)
        return false;
    *read = (struct vsr_store_read){v->status.stored_sequence,
                                    first,
                                    first + count,
                                    {0, 0},
                                    bytes,
                                    VSR_LOAD_LOG,
                                    count};
    return vsr_operation_available(v, VSR_OP_LOAD, bytes);
}

bool vsr_protocol_load_log(struct vsr *v, uint64_t first, uint64_t end)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_store_read read;
    if (!log_read(v, first, end, &read) ||
        !vsr_protocol_emit(v, VSR_OP_LOAD, 0, VSR_TAG_LOG, &read, NULL, 0,
                           read.max_bytes))
        return false;
    p->log_loading = true;
    p->load_first = first;
    p->load_end = read.end;
    return true;
}

bool vsr_protocol_store(struct vsr *v, const struct vsr_change *changes,
                        uint32_t count, const uint32_t *leases,
                        uint32_t lease_count, uint64_t append_end,
                        uint64_t committed, uint64_t clients_through,
                        uint64_t *sequence)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->next_sequence == UINT64_MAX) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return false;
    }
    struct vsr_transaction *t = transaction(p, p->next_sequence);
    if (t->sequence != 0)
        return false;
    struct vsr_store store = {p->next_sequence, changes, count, 0};
    /* Mirror the store's retained range so the readable frontier can follow
     * this transaction the moment it is readable, before it is durable. */
    uint64_t begin = 0;
    uint64_t appended = 0;
    uint64_t end = p->written_end;
    bool entries = false;
    bool truncates = false;
    bool restores = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (changes[i].type == VSR_STORE_APPEND) {
            /* Entries the log holds already take no room: each one's copy
             * was counted with it (decisions/uncommitted-tail-moves). */
            if (changes[i].first >= end)
                appended = changes[i].count;
            entries = true;
        } else if (changes[i].type == VSR_STORE_TRUNCATE) {
            truncates = true;
            if (changes[i].first < end)
                end = changes[i].first;
        } else if (changes[i].type == VSR_STORE_TRIM) {
            begin = changes[i].first;
        } else if (changes[i].type == VSR_STORE_RESTORE_CHECKPOINT) {
            const struct vsr_checkpoint *checkpoint = changes[i].data;
            begin = checkpoint == NULL ? 1 : checkpoint->op + 1;
            restores = true;
        }
    }
    if (!vsr_protocol_emit(v, VSR_OP_STORE, 0, VSR_TAG_STORE, &store, leases,
                           lease_count, 0))
        return false;
    take_room(&p->entry_room, appended);
    if (entries)
        p->entry_sequence = p->next_sequence;
    else if (truncates)
        p->truncate_sequence = p->next_sequence;
    *sequence = p->next_sequence++;
    *t = (struct vsr_transaction){*sequence,       append_end, committed,
                                  clients_through, begin,      v->now,
                                  restores,        false,      false};
    for (uint32_t i = 0; i < count; ++i)
        if (changes[i].type == VSR_STORE_HARD_STATE)
            hard_issue(v, changes[i].data, t);
    return true;
}

/* Whether a transaction replacing the indexed client base is emitted but not
 * yet safe. The host may already read past it, while the commitment and the
 * history generation still describe the base it replaces. */
static bool restore_pending(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    for (uint64_t s = p->safe_sequence + 1; s < p->next_sequence; ++s) {
        const struct vsr_transaction *t =
            &p->transactions[s % p->transaction_capacity];
        if (t->sequence == s && t->restores)
            return true;
    }
    return false;
}

bool vsr_protocol_nonce(struct vsr *v, struct vsr_nonce *nonce)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->nonce_counter >= UINT64_MAX - 1) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return false;
    }
    *nonce = (struct vsr_nonce){v->options.incarnation, ++p->nonce_counter};
    return true;
}

/* Once a boundary commits, an old-epoch message must not teach it to a
 * witness before a full donor has the new descriptor on disk. Commit
 * notification enters the epoch; the final old-group send is made there. */
bool vsr_protocol_boundary_pending(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->proposed_boundary != 0 &&
           p->proposed_boundary <= p->stable_commit &&
           p->notified_commit < p->proposed_boundary;
}

bool vsr_protocol_ready(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return v->status.state == VSR_STATE_NORMAL && p->boot == BOOT_READY &&
           p->self != VSR_INDEX_NONE && !v->previous_history.frozen &&
           p->epoch.phase != VSR_EPOCH_TRANSFERRING && !p->hard_dirty &&
           p->safe_sequence >= p->hard_sequence &&
           !vsr_protocol_boundary_pending(v);
}

/* A NORMAL primary that waits for its disk or for its quorum proposes nothing
 * and answers BUSY to what would wait for a proposal or its commitment
 * (decisions/stuck-disk-stands-aside). */
static bool turns_away(const struct vsr *v)
{
    return v->status.state == VSR_STATE_NORMAL &&
           v->status.primary == v->options.replica &&
           (vsr_protocol_aside(v) ||
            (v->status.waiting & VSR_WAITING_QUORUM) != 0);
}

static bool proposal_room(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (!vsr_protocol_ready(v) || v->status.primary != v->options.replica ||
        v->status.role != VSR_MEMBER_FULL || turns_away(v))
        return false;
    if (p->log_end >= UINT64_MAX - 1) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return false;
    }
    const uint32_t entries = v->options.limits.log_cache_entries;
    if (entries == 0) /* Rejected by validation; keeps analyzers honest. */
        return false;
    struct vsr_log_slot *s = &p->log[(p->log_end - 1) % entries];
    if (s->used &&
        (s->sequence == 0 || s->sequence > v->status.stored_sequence))
        return false;
    /* This fence survives cache eviction of an uncommitted boundary. */
    if (p->proposed_boundary != 0)
        return false;
    return vsr_protocol_entry_room(v, 1);
}

bool vsr_protocol_noop(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (!proposal_room(v))
        return false;
    struct vsr_entry entry = {p->log_end,  v->status.epoch,  v->status.view,
                              {{0, 0}, 0}, VSR_REQUEST_NOOP, 0,
                              NULL};
    if (!vsr_protocol_log_put(v, &entry, VSR_INDEX_NONE, 0))
        return false;
    if (p->log_end == p->written_end && v->options.batch_delay_ns != 0)
        p->append_at = vsr_after(v, v->options.batch_delay_ns);
    p->log_end++;
    return true;
}

static int request_event(struct vsr *v, const struct vsr_event *event,
                         uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_route *free_route = NULL;
    uint32_t immediate_reply = UINT32_MAX;
    bool query = event->type == VSR_EVENT_CLIENT_QUERY;
    struct vsr_request query_request = {0};
    if (query)
        query_request.id.client = *(const struct vsr_id *)event->data;
    const struct vsr_request *request = query ? &query_request : event->data;
    struct vsr_id client = request->id.client;
    for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i) {
        struct vsr_route *r = &p->routes[i];
        if (r->state == VSR_ROUTE_FREE && free_route == NULL)
            free_route = r;
        if (!query && r->state != VSR_ROUTE_FREE && !r->query &&
            vsr_request_id_equal(r->request.id, request->id)) {
            struct vsr_log_slot *original =
                r->op == 0 ? NULL : vsr_protocol_log_find(v, r->op);
            struct vsr_request known = r->request;
            if (r->lease == VSR_INDEX_NONE && original != NULL)
                known = (struct vsr_request){
                    original->entry.request, original->entry.epoch,
                    original->entry.type, 0, original->entry.body};
            if ((r->lease != VSR_INDEX_NONE || original != NULL) &&
                !vsr_request_equal(&known, request)) {
                immediate_reply = VSR_REPLY_INVALID;
                continue;
            }
            r->route = event->id;
            /* A round that started before this attempt came says nothing about
             * it, not even in a LIMIT not yet emitted. The deadline stays the
             * first attempt's, so that attempts can't put it off. */
            if (r->round.number != 0)
                vsr_reads_ask(v, &r->round);
            if (r->state == VSR_ROUTE_REPLY && r->reply == VSR_REPLY_LIMIT)
                r->state = VSR_ROUTE_DECIDE;
            return VSR_OK;
        }
        if (!query && r->state != VSR_ROUTE_FREE &&
            r->state != VSR_ROUTE_REPLY && !r->query &&
            vsr_id_equal(r->request.id.client, client) &&
            r->request.id.number != request->id.number)
            immediate_reply = r->request.id.number < request->id.number
                                  ? VSR_REPLY_BUSY
                                  : VSR_REPLY_STALE_REQUEST;
    }
    if (free_route == NULL)
        return VSR_AGAIN;
    struct vsr_route *r = free_route;
    r->query = query;
    r->route = event->id;
    r->request = query ? (struct vsr_request){{client, 0},
                                              v->status.epoch,
                                              VSR_REQUEST_COMMAND,
                                              0,
                                              NULL}
                       : *request;
    r->check_epoch =
        !query && request->type == VSR_REQUEST_CHECK_EPOCH
            ? ((const struct vsr_check_epoch *)request->body)->epoch
            : 0;
    r->lease = r->result_lease = VSR_INDEX_NONE;
    /* A failed retain has failed the engine; the route stays free. */
    if (!query && !vsr_lease_retain(v, lease))
        return VSR_OK;
    if (!query)
        r->lease = lease;
    r->state = VSR_ROUTE_CLIENT;
    if (immediate_reply != UINT32_MAX)
        route_reply(r, immediate_reply);
    else if (v->status.role == VSR_MEMBER_WITNESS ||
             (!query && v->status.primary != v->options.replica))
        route_reply(r, VSR_REPLY_NOT_PRIMARY);
    else if (v->status.state != VSR_STATE_NORMAL || (!query && turns_away(v)))
        route_reply(r, VSR_REPLY_BUSY);
    return VSR_OK;
}

static void refresh_route(struct vsr *v, struct vsr_route *r)
{
    vsr_lease_release(v, r->result_lease);
    r->result_lease = VSR_INDEX_NONE;
    memset(&r->completed, 0, sizeof(r->completed));
    r->latest = r->latest_op = r->op = 0;
    r->executed = false;
    r->history_generation = vsr_protocol(v)->history_generation;
    r->state = VSR_ROUTE_CLIENT;
}

static bool load_route(struct vsr *v, struct vsr_route *r, uint32_t type)
{
    struct vsr_protocol *p = vsr_protocol(v);
    /* A restored base is readable before it is safe, and its records may lie
     * above the commitment until then. Its publication starts every loading
     * route again from CLIENT, so waiting loses nothing. */
    if (restore_pending(v))
        return false;
    if (r->history_generation != p->history_generation) {
        refresh_route(v, r);
        type = VSR_LOAD_CLIENT;
    }
    uint64_t bytes = type == VSR_LOAD_CLIENT ? v->options.limits.result_bytes
                                             : v->options.limits.command_bytes;
    struct vsr_store_read read = {
        v->status.stored_sequence, 0, 0, r->request.id.client, bytes, type, 1};
    uint64_t tag = type == VSR_LOAD_CLIENT ? VSR_TAG_CLIENT : VSR_TAG_REQUEST;
    tag |= (uint64_t)(r - p->routes) << 32;
    if (!vsr_protocol_emit(v, VSR_OP_LOAD, 0, tag, &read, NULL, 0, bytes))
        return false;
    r->read_sequence = read.sequence;
    r->state = type == VSR_LOAD_CLIENT ? VSR_ROUTE_CLIENT_LOADING
                                       : VSR_ROUTE_REQUEST_LOADING;
    return true;
}

/* view_timeout_ns after since, or after the first TIME for what came before
 * it; VSR_NO_DEADLINE for a cause that doesn't hold. */
static uint64_t waiting_onset(const struct vsr *v, uint64_t since)
{
    const uint64_t timeout = v->options.view_timeout_ns;
    if (since == VSR_NO_DEADLINE)
        return VSR_NO_DEADLINE;
    if (since < v->origin)
        since = v->origin;
    return timeout >= VSR_NO_DEADLINE - since ? VSR_NO_DEADLINE
                                              : since + timeout;
}

static bool awaits_round(const struct vsr *v, const struct vsr_route *r)
{
    return r->state == VSR_ROUTE_DECIDE &&
           vsr_reads_round(v, &r->round) == VSR_ROUND_WAITING;
}

bool vsr_protocol_awaits(const struct vsr *v, uint64_t round)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i)
        if (awaits_round(v, &p->routes[i]) &&
            p->routes[i].round.number <= round)
            return true;
    return false;
}

/* LIMIT is final for the client, and a primary deposed without knowing it may
 * lack a request that a later view executed. So the route first waits for a
 * read round that starts after it asked; a quorum still in this view proves
 * that no later one was established when the request came. */
static bool limit_route(struct vsr *v, struct vsr_route *r)
{
    switch (vsr_reads_round(v, &r->round)) {
    case VSR_ROUND_NONE:
        vsr_reads_ask(v, &r->round);
        r->asked_at = v->now;
        return true;
    case VSR_ROUND_CONFIRMED:
        route_reply(r, VSR_REPLY_LIMIT);
        return true;
    default:
        if (!v->time_set || waiting_onset(v, r->asked_at) > v->now)
            return false;
        route_reply(r, VSR_REPLY_BUSY);
        return true;
    }
}

static bool rebasing(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return v->previous_history.frozen ||
           VSR_VIEW_RESTART(v->status.view) >
               VSR_VIEW_RESTART(p->last_normal_view);
}

static bool decide_route(struct vsr *v, struct vsr_route *r)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (rebasing(v))
        return false;
    if (r->history_generation != p->history_generation) {
        refresh_route(v, r);
        return true;
    }
    const struct vsr_entry *known = NULL;
    uint64_t latest = r->latest, latest_op = r->latest_op;
    /* Merge the immutable read revision with proposals and result transactions
     * submitted while those reads were outstanding. Only an entry of the
     * route's own request number can show contents that differ from it: the
     * waiting routes or the client cache may still raise latest past an older
     * entry found here. */
    for (uint32_t i = 0; i < v->options.limits.log_cache_entries; ++i) {
        struct vsr_log_slot *s = &p->log[i];
        if (s->used &&
            vsr_id_equal(s->entry.request.client, r->request.id.client) &&
            s->entry.request.number >= latest) {
            latest = s->entry.request.number;
            latest_op = s->entry.op;
            if (s->entry.request.number == r->request.id.number)
                known = &s->entry;
        }
    }
    for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i) {
        struct vsr_route *other = &p->routes[i];
        if (other != r && !other->query && other->state == VSR_ROUTE_WAIT &&
            vsr_id_equal(other->request.id.client, r->request.id.client) &&
            other->request.id.number > latest) {
            latest = other->request.id.number;
            latest_op = other->op;
        }
    }
    struct vsr_client_slot *cached = client_slot(v, r->request.id.client);
    if (cached->request > latest) {
        latest = cached->request;
        latest_op = cached->request_op;
    }
    if (cached->completed > r->completed.request.number &&
        cached->completed_op <= p->clients_stored) {
        vsr_lease_release(v, r->result_lease);
        r->result_lease = VSR_INDEX_NONE;
        r->executed = false;
        r->state = VSR_ROUTE_CLIENT;
        return true;
    }
    r->latest = latest;
    r->latest_op = latest_op;
    const bool limited = latest == 0 && !another_client(v);
    if (!limited) /* No LIMIT to confirm, and no deadline to keep. */
        r->round = (struct vsr_read_round){0};
    if (r->query) {
        r->executed = latest != 0 && latest == r->completed.request.number;
        route_reply(r, latest == 0 ? VSR_REPLY_CLIENT_UNKNOWN
                                   : VSR_REPLY_CLIENT_STATE);
        return true;
    }
    uint64_t number = r->request.id.number;
    if (r->completed.request.number == number &&
        r->request.type == VSR_REQUEST_CHECK_EPOCH &&
        !vsr_epochs_ready(v, r->check_epoch))
        return false;
    if (r->completed.request.number == number) {
        r->op = r->completed.op;
        r->executed = true;
        route_reply(r, VSR_REPLY_OK);
    } else if (latest > number || r->completed.request.number > number) {
        route_reply(r, VSR_REPLY_STALE_REQUEST);
    } else if (latest == number && latest_op != 0) {
        if (known != NULL && r->lease != VSR_INDEX_NONE) {
            struct vsr_request old = {known->request, known->epoch, known->type,
                                      0, known->body};
            if (!vsr_request_equal(&old, &r->request)) {
                route_reply(r, VSR_REPLY_INVALID);
                return true;
            }
        }
        if (turns_away(v)) {
            route_reply(r, VSR_REPLY_BUSY);
            return true;
        }
        r->op = latest_op;
        r->state = VSR_ROUTE_WAIT;
    } else if (latest > r->completed.request.number) {
        route_reply(r, VSR_REPLY_BUSY);
    } else if (r->request.epoch != v->status.epoch) {
        route_reply(r, VSR_REPLY_NEW_EPOCH);
    } else if (v->status.state != VSR_STATE_NORMAL ||
               v->status.primary != v->options.replica) {
        route_reply(r, VSR_REPLY_NOT_PRIMARY);
    } else if (r->lease == VSR_INDEX_NONE) {
        /* The route gave up its request once the entry was stored, and a
         * restored checkpoint covers that op with another entry. No body is
         * left to propose or, in the rules below, to read: the client sends
         * the request again, as after reject_discarded_routes. */
        route_reply(r, VSR_REPLY_NOT_PRIMARY);
    } else if (r->request.type == VSR_REQUEST_RECONFIGURE &&
               ((const struct vsr_membership *)r->request.body)->epoch !=
                   v->status.epoch + 1) {
        route_reply(r, VSR_REPLY_INVALID);
    } else if (p->proposed_boundary != 0 ||
               (r->request.type == VSR_REQUEST_RECONFIGURE &&
                p->epoch.phase != VSR_EPOCH_STEADY)) {
        route_reply(r, VSR_REPLY_BUSY);
    } else if (r->request.type == VSR_REQUEST_CHECK_EPOCH &&
               ((const struct vsr_check_epoch *)r->request.body)->epoch >
                   r->request.epoch) {
        route_reply(r, VSR_REPLY_INVALID);
    } else if (turns_away(v)) {
        route_reply(r, VSR_REPLY_BUSY);
    } else if (limited) {
        return limit_route(v, r);
    } else {
        if (!proposal_room(v))
            return false;
        struct vsr_entry entry = {p->log_end,      v->status.epoch,
                                  v->status.view,  r->request.id,
                                  r->request.type, 0,
                                  r->request.body};
        if (!vsr_protocol_log_put(v, &entry, r->lease, 0))
            return false;
        if (p->log_end == p->written_end && v->options.batch_delay_ns != 0)
            p->append_at = vsr_after(v, v->options.batch_delay_ns);
        vsr_protocol_log_find(v, entry.op)->new_client = latest == 0;
        p->log_end++;
        r->op = entry.op;
        r->state = VSR_ROUTE_WAIT;
        remember(v, entry.request, entry.op, false);
    }
    return true;
}

static bool routes_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    for (uint32_t n = 0; n < v->options.limits.pending_requests; ++n) {
        uint32_t i = p->route_cursor;
        p->route_cursor =
            i + 1 == v->options.limits.pending_requests ? 0 : i + 1;
        struct vsr_route *r = &p->routes[i];
        /* The later view must not answer from the old client table or suffix,
         * nor from the rebuilt application before its history is installed.
         * Release the route rather than pin input needed for state transfer. */
        if (rebasing(v) && r->state != VSR_ROUTE_FREE &&
            r->state != VSR_ROUTE_CLIENT_LOADING &&
            r->state != VSR_ROUTE_REQUEST_LOADING) {
            refresh_route(v, r);
            route_reply(r, VSR_REPLY_BUSY);
        }
        switch (r->state) {
        case VSR_ROUTE_CLIENT:
            if (load_route(v, r, VSR_LOAD_CLIENT))
                return true;
            break;
        case VSR_ROUTE_REQUEST:
            if (load_route(v, r, VSR_LOAD_REQUEST))
                return true;
            break;
        case VSR_ROUTE_DECIDE:
            if (decide_route(v, r))
                return true;
            break;
        case VSR_ROUTE_REPLY:
            /* Restoring a checkpoint replaces the indexed client base, so an
             * executed reply decided from the previous revision is no longer
             * backed by a stored record. Decide it again from the restored
             * revision, as a load completing after restoration would, and
             * hold it until an outstanding restoration is safe: the host may
             * execute the reply after that store. */
            if (r->executed) {
                if (r->history_generation != p->history_generation) {
                    refresh_route(v, r);
                    return true;
                }
                if (restore_pending(v))
                    break;
            }
            if (send_reply(v, r))
                return true;
            break;
        case VSR_ROUTE_WAIT: {
            /* The indexed store owns the payload once the append carrying
             * it is stored. Its cache placement proves that early, but the
             * placement can be evicted before the proposal is decided: a
             * primary demoted with proposals in flight would otherwise pin
             * every such payload through the view change and starve the
             * transfer loads the minimum budget provisions. */
            const struct vsr_log_slot *slot = vsr_protocol_log_find(v, r->op);
            bool stored = r->op < p->stable_end ||
                          (r->op < p->written_end && slot != NULL &&
                           slot->sequence <= v->status.stored_sequence);
            if (r->lease != VSR_INDEX_NONE && stored) {
                vsr_lease_release(v, r->lease);
                r->lease = VSR_INDEX_NONE;
                r->request.body = NULL;
                return true;
            }
            if (r->op <= p->clients_stored) {
                r->state = VSR_ROUTE_CLIENT;
                return true;
            }
            if (turns_away(v)) {
                route_reply(r, VSR_REPLY_BUSY);
                return true;
            }
            break;
        }
        default:
            break;
        }
    }
    return false;
}

static bool commit_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (!vsr_protocol_ready(v) || v->status.primary != v->options.replica)
        return false;
    uint64_t chosen = p->desired_commit;
    uint32_t quorum = p->current.count - p->current.faults;
    for (uint32_t i = 0; i < p->current.count; ++i) {
        uint64_t candidate = p->peers[i].prepared;
        if (candidate <= chosen || candidate >= p->stable_end)
            continue;
        uint32_t votes = 0;
        for (uint32_t j = 0; j < p->current.count; ++j)
            if (p->peers[j].prepared >= candidate)
                votes++;
        if (votes >= quorum)
            chosen = candidate;
    }
    if (chosen == p->desired_commit)
        return false;
    p->desired_commit = chosen;
    p->hard_dirty = true;
    return true;
}

/* The entries one PREPARE from first can carry: consecutive, cached and safely
 * stored, within the batch and message limits. */
static uint32_t prepare_count(const struct vsr *v, uint64_t first, uint64_t end)
{
    uint32_t count = 0;
    uint64_t bytes = 0;
    while (first + count < end && count < v->options.limits.batch_entries) {
        const struct vsr_log_slot *s = vsr_protocol_log_find(v, first + count);
        if (s == NULL)
            break;
        uint64_t payload = entry_payload(&s->entry);
        if (payload > v->options.limits.message_bytes - bytes)
            break;
        bytes += payload;
        count++;
    }
    return count;
}

/* Publishes the cached range in the envelope supplied by the caller. */
static bool emit_prepare(struct vsr *v, struct vsr_message message,
                         uint64_t peer, uint64_t tag, uint64_t first,
                         uint32_t count, uint64_t committed)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_operation *op =
        vsr_operation_acquire(v, VSR_OP_SEND, peer, tag, 0);
    if (op == NULL)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        const struct vsr_log_slot *s = vsr_protocol_log_find(v, first + i);
        if (!vsr_operation_hold(v, op, s->lease)) {
            vsr_operation_abort(v, op);
            return false;
        }
        p->batch[i] = s->entry;
    }
    struct vsr_prepare prepare = {{p->batch, count, 0}, committed};
    message.type = VSR_MSG_PREPARE;
    message.number = first + count - 1;
    message.body = &prepare;
    if (vsr_operation_copy(op, &message) != VSR_OK) {
        vsr_operation_abort(v, op);
        return false;
    }
    vsr_operation_publish(v, op);
    return true;
}

static bool send_prepare(struct vsr *v, uint32_t i, uint64_t first)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_peer *peer = &p->peers[i];
    uint32_t count = prepare_count(v, first, p->stable_end);
    const uint64_t last = first + count - 1;
    const uint64_t commit = p->stable_commit < last ? p->stable_commit : last;
    struct vsr_message message = {.cluster = v->options.cluster,
                                  .epoch = v->status.epoch,
                                  .view = v->status.view,
                                  .from = v->options.replica};
    if (!emit_prepare(v, message, peer->id, VSR_TAG_SEND, first, count,
                      commit)) {
        /* Wait for a slot without loading a different peer's entries and
         * evicting these. */
        p->peer_cursor = i;
        return false;
    }
    peer->sent = last;
    peer->commit_sent = commit;
    peer->sending = true;
    peer->retry_at = vsr_after(v, v->options.retry_ns);
    return true;
}

bool vsr_protocol_final_commit(struct vsr *v, uint64_t peer, uint64_t view,
                               uint64_t first, uint64_t tag)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const uint64_t end = p->epoch.boundary + 1;
    struct vsr_message message = {v->options.cluster,
                                  p->previous.epoch,
                                  view,
                                  v->options.replica,
                                  VSR_MSG_COMMIT,
                                  0,
                                  p->epoch.boundary,
                                  NULL};
    /* Do not load for the final send. Use PREPARE only if it can carry the
     * commitment without another round trip from a lagging peer. */
    if (first < end && first >= p->readable_begin) {
        uint32_t count = prepare_count(v, first, end);
        if (first + count == end)
            return emit_prepare(v, message, peer, tag, first, count, end - 1);
    }
    return vsr_protocol_emit(v, VSR_OP_SEND, peer, tag, &message, NULL, 0, 0);
}

static bool network_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (!vsr_protocol_ready(v))
        return false;
    if (v->status.primary != v->options.replica) {
        struct vsr_peer *self = &p->peers[p->self];
        if (!self->sending &&
            (self->sent < p->stable_end - 1 || self->heartbeat)) {
            if (!vsr_protocol_send(v, v->status.primary, VSR_MSG_PREPARE_OK,
                                   p->stable_end - 1, NULL, VSR_INDEX_NONE))
                return false;
            self->sent = p->stable_end - 1;
            self->heartbeat = false;
            self->sending = true;
            return true;
        }
        return false;
    }
    /* A primary that waits for its disk falls silent, so its backups elect
     * (decisions/stuck-disk-stands-aside). */
    if (vsr_protocol_aside(v))
        return false;
    for (uint32_t n = 0; n < p->current.count; ++n) {
        uint32_t i = p->peer_cursor;
        p->peer_cursor = i + 1 == p->current.count ? 0 : i + 1;
        struct vsr_peer *peer = &p->peers[i];
        if (i == p->self || peer->sending)
            continue;
        uint64_t first =
            (peer->sent > peer->prepared ? peer->sent : peer->prepared) + 1;
        uint64_t number = p->stable_commit;
        /* PREPARE can only resume from the retained log. A peer acknowledged
         * below it falls through to COMMIT: the commit number is beyond its
         * history, so it discovers an offer and fetches state instead. */
        if (first < p->stable_end && first >= p->readable_begin) {
            if (vsr_protocol_log_find(v, first) != NULL)
                return send_prepare(v, i, first);
            if (vsr_protocol_load_log(v, first, p->stable_end)) {
                /* Serve this peer first once its entries arrive. A small
                 * cache cannot hold every lagging peer's next entry at once;
                 * rotating past it would evict the loaded entry for another
                 * peer's load before it is ever sent. Polls that run while
                 * the load is outstanding rotate past this peer, so the
                 * completion restores the cursor. */
                p->peer_cursor = i;
                p->load_peer = i;
                return true;
            }
            /* Its entries load, or can't be loaded yet: the heartbeat goes on
             * with what the peer holds, so it sees no gap and doesn't elect
             * (decisions/stuck-disk-stands-aside). */
            if (peer->prepared < number)
                number = peer->prepared;
        }
        if (peer->heartbeat || peer->commit_sent < number) {
            if (!vsr_protocol_send(v, peer->id, VSR_MSG_COMMIT, number, NULL,
                                   VSR_INDEX_NONE)) {
                p->peer_cursor = i;
                return false;
            }
            peer->heartbeat = false;
            peer->commit_sent = number;
            peer->sending = true;
            return true;
        }
    }
    return false;
}

static bool apply_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    const uint64_t first = v->status.applied + 1;
    const bool replay = p->replay || first <= p->replay_through;
    if (p->application_busy || p->results_pending ||
        v->status.role != VSR_MEMBER_FULL || first > p->stable_commit ||
        (p->boot != BOOT_READY && !replay))
        return false;
    /* A transition that forbids application must not load entries it cannot
     * use: the pinned cache entry would only be evicted under input pressure
     * and reloaded here, starving the input that ends the transition. */
    if (first > p->notified_commit || !vsr_extension_apply_ready(v))
        return false;
    if (vsr_protocol_log_find(v, first) == NULL)
        return vsr_protocol_load_log(v, first, p->stable_commit + 1);
    uint64_t available = vsr_protocol_available_bytes(v);
    uint64_t per = v->options.limits.result_bytes;
    uint32_t maximum = v->options.limits.batch_entries;
    if (per != 0 && available / per < maximum)
        maximum = (uint32_t)(available / per);
    if (maximum == 0)
        return false;
    uint32_t count = 0;
    for (uint64_t n = first; n <= p->stable_commit && count < maximum; ++n) {
        struct vsr_log_slot *s = vsr_protocol_log_find(v, n);
        if (s == NULL || n > p->notified_commit ||
            (replay && !p->replay && n > p->replay_through) ||
            !vsr_extension_apply_allowed(v, &s->entry))
            break;
        p->batch[count++] = s->entry;
    }
    if (count == 0)
        return false;
    /* Reserve only the eligible batch's possible results. The remaining
     * completion budget stays available to concurrent storage and inputs. */
    struct vsr_operation *op = vsr_operation_acquire(
        v, VSR_OP_APPLY, 0, VSR_TAG_APPLY, (uint64_t)count * per);
    if (op == NULL)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        struct vsr_log_slot *s =
            &p->log[(first + i - 1) % v->options.limits.log_cache_entries];
        if (!vsr_operation_hold(v, op, s->lease)) {
            vsr_operation_abort(v, op);
            return false;
        }
    }
    struct vsr_apply apply = {
        {p->batch, count, 0}, first + count - 1, replay ? 1u : 0u, 0};
    if (vsr_operation_copy(op, &apply) != VSR_OK) {
        vsr_operation_abort(v, op);
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return true;
    }
    p->application_busy = true;
    vsr_operation_publish(v, op);
    return true;
}

static int normal_message(struct vsr *v, const struct vsr_message *m,
                          uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (!vsr_id_equal(m->cluster, v->options.cluster) ||
        m->epoch != v->status.epoch || m->view != v->status.view ||
        v->status.state != VSR_STATE_NORMAL || v->previous_history.frozen)
        return VSR_OK;
    uint32_t sender = vsr_member_index(&p->current, m->from);
    if (sender == VSR_INDEX_NONE || sender == p->self)
        return VSR_OK;
    if (m->type == VSR_MSG_PREPARE_OK &&
        v->status.primary == v->options.replica) {
        if (m->number < p->stable_end && m->number > p->peers[sender].prepared)
            p->peers[sender].prepared = m->number;
        return VSR_OK;
    }
    if (m->from != v->status.primary || v->status.primary == v->options.replica)
        return VSR_OK;
    if (m->type == VSR_MSG_COMMIT) {
        p->election_at = vsr_after(v, v->options.view_timeout_ns);
        if (m->number > p->desired_commit) {
            p->desired_commit =
                m->number < p->log_end ? m->number : p->log_end - 1;
            p->hard_dirty = p->desired_commit > p->stable_commit;
        }
        return VSR_OK;
    }
    if (m->type != VSR_MSG_PREPARE)
        return VSR_OK;
    /* A PREPARE of the view's primary shows it alive, whatever this replica
     * takes of it (decisions/messages-dropped-not-refused). */
    p->election_at = vsr_after(v, v->options.view_timeout_ns);
    const struct vsr_prepare *prepare = m->body;
    uint64_t first = prepare->batch.entries[0].op;
    if (first > p->log_end)
        return VSR_OK;
    /* Only the new entries that fit are taken, in the store and in the cache.
     * The primary sends the rest again after retry_ns, from the position this
     * replica acknowledges. */
    const uint64_t room = entries_left(v), known_end = p->log_end;
    uint64_t end = first + prepare->batch.count;
    bool cut = end > known_end && end - known_end > room;
    if (cut)
        end = known_end + room;
    /* Verify every replacement before anything is pinned, and cut at the first
     * new entry whose cache slot holds an entry not yet stored. */
    for (uint32_t i = 0; i < prepare->batch.count; ++i) {
        const struct vsr_entry *entry = &prepare->batch.entries[i];
        if (entry->op >= end)
            break;
        struct vsr_log_slot *s = vsr_protocol_log_find(v, entry->op);
        if (s != NULL && !vsr_entry_equal(&s->entry, entry)) {
            vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
            return VSR_OK;
        }
        if (entry->op < p->log_end)
            continue;
        s = &p->log[(entry->op - 1) % v->options.limits.log_cache_entries];
        if (s->used &&
            (s->sequence == 0 || s->sequence > v->status.stored_sequence)) {
            end = entry->op;
            cut = true;
            break;
        }
    }
    for (uint32_t i = 0; i < prepare->batch.count; ++i) {
        const struct vsr_entry *entry = &prepare->batch.entries[i];
        if (entry->op >= end)
            break;
        if (entry->op < p->log_end)
            continue;
        if (!vsr_protocol_log_put(v, entry, lease, 0)) {
            vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
            return VSR_OK;
        }
        p->log_end++;
        if (entry->type != VSR_REQUEST_NOOP)
            remember(v, entry->request, entry->op, false);
    }
    const uint64_t committed =
        prepare->committed < p->log_end ? prepare->committed : p->log_end - 1;
    if (committed > p->desired_commit) {
        p->desired_commit = committed;
        p->hard_dirty = true;
    }
    if (cut)
        p->cut_until = vsr_after(v, v->options.view_timeout_ns);
    p->peers[p->self].heartbeat = true;
    return VSR_OK;
}

int vsr_protocol_event(struct vsr *v, const struct vsr_event *event,
                       uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    /* The restart shapes are admitted but do not participate in any round yet. */
    if (event->type == VSR_EVENT_RESTART)
        return VSR_OK;
    if (event->type == VSR_EVENT_MESSAGE) {
        const struct vsr_message *message = event->data;
        if (message->type == VSR_MSG_RESTART_CALL ||
            message->type == VSR_MSG_RESTART_ANSWER)
            return VSR_OK;
    }
    bool handled = false;
    int result = vsr_extension_event(v, event, lease, &handled);
    if (handled || result != VSR_OK)
        return result;
    switch (event->type) {
    case VSR_EVENT_TIME:
        if (p->heartbeat_at == VSR_NO_DEADLINE)
            p->heartbeat_at = vsr_after(v, v->options.heartbeat_ns);
        if (p->election_at == VSR_NO_DEADLINE)
            p->election_at = vsr_after(v, v->options.view_timeout_ns);
        if (v->now >= p->heartbeat_at) {
            for (uint32_t i = 0; i < p->current.count; ++i)
                p->peers[i].heartbeat = true;
            p->heartbeat_at = vsr_after(v, v->options.heartbeat_ns);
        }
        for (uint32_t i = 0; i < p->current.count; ++i) {
            struct vsr_peer *peer = &p->peers[i];
            if (peer->retry_at == VSR_NO_DEADLINE)
                peer->retry_at = vsr_after(v, v->options.retry_ns);
            if (v->now >= peer->retry_at) {
                peer->sent = peer->prepared;
                peer->retry_at = vsr_after(v, v->options.retry_ns);
            }
        }
        return VSR_OK;
    case VSR_EVENT_REQUEST:
    case VSR_EVENT_CLIENT_QUERY:
        return request_event(v, event, lease);
    case VSR_EVENT_MESSAGE:
        return normal_message(v, event->data, lease);
    case VSR_EVENT_CHECKPOINT:
        p->checkpoint_requested = true;
        return VSR_OK;
    case VSR_EVENT_ROOM:
        p->entry_room = event->id;
        return VSR_OK;
    case VSR_EVENT_CLIENT_ROOM:
        p->client_room = event->id;
        return VSR_OK;
    default:
        return VSR_OK;
    }
}

static void load_failure(struct vsr *v, const struct vsr_operation *op,
                         const struct vsr_event *event)
{
    vsr_fail(v, VSR_FAILURE_STORAGE, op, event->status);
}

static void boot_complete(struct vsr *v, struct vsr_operation *op,
                          const struct vsr_event *event, uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (event->status == VSR_IO_RETRY) {
        p->boot = BOOT_LOAD;
        return;
    }
    if (event->status == VSR_IO_NOT_FOUND) {
        if (v->options.start_mode == VSR_START_NEW) {
            p->identity_pending = p->hard_dirty = true;
            p->boot = BOOT_CREATE;
        } else {
            p->boot = BOOT_RECOVER;
            vsr_extension_boot_missing(v);
        }
        return;
    }
    if (event->status != VSR_IO_OK) {
        load_failure(v, op, event);
        return;
    }
    const struct vsr_loaded *loaded = event->data;
    const struct vsr_recovered *r = loaded->items;
    if (v->options.start_mode != VSR_START_RECOVER ||
        !vsr_id_equal(r->identity.cluster, v->options.cluster) ||
        r->identity.replica != v->options.replica ||
        r->identity.durability != v->options.durability) {
        vsr_fail(v, VSR_FAILURE_IDENTITY, op, VSR_IO_OK);
        return;
    }
    if (r->sequence >= UINT64_MAX - 1) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, op, VSR_IO_OK);
        return;
    }
    v->status.view = r->hard.view;
    v->status.role = r->hard.role;
    vsr_protocol_configuration(v, r->hard.epoch);
    p->next_sequence = r->sequence + 1;
    p->safe_sequence = p->sync_requested = p->sync_completed = r->sequence;
    v->status.stored_sequence = v->status.durable_sequence = r->sequence;
    p->hard_sequence = p->entry_sequence = r->sequence;
    p->start_move = true;
    p->log_begin = p->readable_begin = r->log_begin;
    p->log_end = p->written_end = p->stable_end = r->log_end;
    p->desired_commit = p->stable_commit = v->status.committed =
        r->hard.committed;
    p->last_normal_view = r->hard.last_normal_view;
    p->promised = r->hard.promised;
    p->survived = r->hard.survived;
    p->origin = r->hard.origin;
    p->partial = r->hard.partial;
    p->clients_stored = r->clients_through < r->hard.committed
                            ? r->clients_through
                            : r->hard.committed;
    hard_issue(v, &r->hard, NULL);
    p->boot = BOOT_RECOVER;
    if (!vsr_extension_boot_loaded(v, r, lease)) {
        p->boot = BOOT_INSTALL;
        p->replay = true;
    }
}

static void route_load_complete(struct vsr *v, struct vsr_operation *op,
                                const struct vsr_event *event, uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    uint32_t index = (uint32_t)(op->tag >> 32);
    if (index >= v->options.limits.pending_requests) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, op, VSR_IO_OK);
        return;
    }
    struct vsr_route *r = &p->routes[index];
    bool client = (uint32_t)op->tag == VSR_TAG_CLIENT;
    /* Immutable reads can finish after log selection or snapshot restoration.
     * Their former request index remains valid for that storage revision, but
     * it cannot repopulate the current client cache or decide a new proposal. */
    if (r->history_generation != p->history_generation || rebasing(v)) {
        refresh_route(v, r);
        return;
    }
    if (event->status == VSR_IO_RETRY) {
        r->state = client ? VSR_ROUTE_CLIENT : VSR_ROUTE_REQUEST;
        return;
    }
    if (event->status != VSR_IO_OK) {
        load_failure(v, op, event);
        return;
    }
    const struct vsr_store_read *read = op->output.data;
    const struct vsr_loaded *loaded = event->data;
    if (loaded->sequence != read->sequence) {
        load_failure(v, op, event);
        return;
    }
    if (client) {
        vsr_lease_release(v, r->result_lease);
        r->result_lease = VSR_INDEX_NONE;
        r->executed = false;
        memset(&r->completed, 0, sizeof(r->completed));
        if (loaded->count != 0) {
            const struct vsr_client_record *record = loaded->items;
            if (!vsr_id_equal(record->request.client, read->client) ||
                record->op > v->status.committed) {
                load_failure(v, op, event);
                return;
            }
            r->completed = *record;
            if (record->request.number > r->latest) {
                r->latest = record->request.number;
                r->latest_op = record->op;
            }
            remember(v, record->request, record->op, true);
            if (r->query || record->request.number == r->request.id.number) {
                /* A failed retain has failed the engine; keep no result. */
                if (!vsr_lease_retain(v, lease))
                    return;
                r->result_lease = lease;
            } else
                memset(&r->completed.result, 0, sizeof(r->completed.result));
            if (!r->query && record->request.number >= r->request.id.number) {
                r->state = VSR_ROUTE_DECIDE;
                return;
            }
        }
        r->state = VSR_ROUTE_REQUEST;
    } else {
        if (loaded->count != 0) {
            const struct vsr_entry *entry = loaded->items;
            if (!vsr_id_equal(entry->request.client, read->client) ||
                entry->op >= p->written_end) {
                load_failure(v, op, event);
                return;
            }
            if (entry->request.number > r->latest) {
                r->latest = entry->request.number;
                r->latest_op = entry->op;
            }
            remember(v, entry->request, entry->op, false);
            if (!r->query &&
                vsr_request_id_equal(entry->request, r->request.id) &&
                r->lease != VSR_INDEX_NONE) {
                struct vsr_request old = {entry->request, entry->epoch,
                                          entry->type, 0, entry->body};
                if (!vsr_request_equal(&old, &r->request)) {
                    route_reply(r, VSR_REPLY_INVALID);
                    return;
                }
            }
        }
        r->state = VSR_ROUTE_DECIDE;
    }
}

void vsr_protocol_complete(struct vsr *v, struct vsr_operation *op,
                           const struct vsr_event *event, uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    uint32_t tag = (uint32_t)op->tag;
    if (v->status.state == VSR_STATE_RETIRED)
        return;
    if (tag >= VSR_TAG_EXTENSION) {
        vsr_extension_complete(v, op, event, lease);
        return;
    }
    switch (tag) {
    case VSR_TAG_BOOT:
        boot_complete(v, op, event, lease);
        break;
    case VSR_TAG_STORE: {
        const struct vsr_store *store = op->output.data;
        struct vsr_transaction *t = transaction(p, store->sequence);
        if (t->sequence != store->sequence) {
            vsr_fail(v, VSR_FAILURE_INVARIANT, op, VSR_IO_OK);
            return;
        }
        t->completed = true;
        advance_transactions(v);
        break;
    }
    case VSR_TAG_SYNC:
        p->sync_busy = false;
        if (op->output.arg > p->sync_completed)
            p->sync_completed = op->output.arg;
        advance_transactions(v);
        break;
    case VSR_TAG_INSTALL:
        p->application_busy = false;
        if (p->replay && p->stable_commit != 0)
            p->boot = BOOT_READY;
        else {
            p->replay = false;
            vsr_protocol_normal(v);
        }
        break;
    case VSR_TAG_CLIENT:
    case VSR_TAG_REQUEST:
        route_load_complete(v, op, event, lease);
        break;
    case VSR_TAG_LOG: {
        p->log_loading = false;
        if (p->load_peer != VSR_INDEX_NONE) {
            p->peer_cursor = p->load_peer;
            p->load_peer = VSR_INDEX_NONE;
        }
        if (event->status == VSR_IO_RETRY)
            break;
        if (event->status != VSR_IO_OK) {
            load_failure(v, op, event);
            break;
        }
        const struct vsr_loaded *loaded = event->data;
        const struct vsr_store_read *read = op->output.data;
        if (loaded->sequence != read->sequence) {
            load_failure(v, op, event);
            break;
        }
        const struct vsr_entry *entries = loaded->items;
        for (uint32_t i = 0; i < loaded->count; ++i)
            if (!vsr_protocol_log_put(v, &entries[i], lease, read->sequence)) {
                /* Concurrent appends may occupy a now-stale cache placement;
                 * the immutable storage range remains reloadable. */
                break;
            }
        break;
    }
    case VSR_TAG_APPLY: {
        const struct vsr_apply *apply = op->output.data;
        const struct vsr_applied *applied = event->data;
        p->application_busy = false;
        p->results_count = 0;
        for (uint32_t i = 0; i < apply->batch.count; ++i) {
            const struct vsr_entry *entry = &apply->batch.entries[i];
            if (entry->type != VSR_REQUEST_NOOP) {
                p->results[p->results_count++] = (struct vsr_client_record){
                    entry->request, entry->op, applied->results[i]};
                remember(v, entry->request, entry->op, true);
            }
        }
        p->applied_view = apply->batch.entries[apply->batch.count - 1].view;
        v->status.applied = apply->through;
        /* The store needs the batch only for a record it lacks: a NOOP has
         * none, and a replay runs again what the log holds the results of. */
        if (p->results_count == 0 ||
            p->results[p->results_count - 1].op <= p->clients_stored) {
            if (p->clients_stored < apply->through)
                p->clients_stored = apply->through;
            break;
        }
        /* A failed retain has failed the engine; the results are dropped. */
        if (!vsr_lease_retain(v, lease))
            break;
        p->results_lease = lease;
        p->results_through = apply->through;
        p->results_sequence = 0;
        p->results_pending = true;
        break;
    }
    case VSR_TAG_RECLAIM:
        p->reclaim_busy = false;
        if (event->status == VSR_IO_OK)
            p->reclaimed_sequence = op->output.arg;
        else
            p->reclaim_sequence = p->reclaimed_sequence;
        break;
    case VSR_TAG_SEND: {
        const struct vsr_message *message = op->output.data;
        if (message->epoch != p->current.epoch) {
            vsr_epochs_old_send_complete(v, message->epoch, op->output.arg);
            break;
        }
        uint32_t i = message->type == VSR_MSG_PREPARE_OK
                         ? p->self
                         : vsr_member_index(&p->current, op->output.arg);
        if (i != VSR_INDEX_NONE) {
            p->peers[i].sending = false;
            if (event->status != VSR_IO_OK) {
                p->peers[i].sent = p->peers[i].prepared;
                p->peers[i].heartbeat = true;
            }
        }
        break;
    }
    default:
        break;
    }
}

static bool reclaim_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->reclaim_busy)
        return false;
    uint64_t floor = v->options.durability == VSR_DURABLE
                         ? v->status.durable_sequence
                         : v->status.stored_sequence;
    uint64_t extension = vsr_extension_min_sequence(v);
    if (extension < floor)
        floor = extension;
    for (uint32_t i = 0; i < v->options.limits.operations; ++i) {
        const struct vsr_operation *op = &v->operations[i];
        if (op->state == VSR_SLOT_FREE || op->state == VSR_SLOT_BUILDING)
            continue;
        uint64_t sequence = UINT64_MAX;
        if (op->output.type == VSR_OP_LOAD) {
            const struct vsr_store_read *read = op->output.data;
            if (read->type != VSR_LOAD_RECOVERY)
                sequence = read->sequence;
        } else if (op->output.type == VSR_OP_SNAPSHOT_CAPTURE) {
            sequence =
                ((const struct vsr_snapshot_task *)op->output.data)->sequence;
        }
        if (sequence < floor)
            floor = sequence;
    }
    if (floor <= p->reclaim_sequence)
        return false;
    if (!vsr_protocol_emit(v, VSR_OP_RECLAIM, floor, VSR_TAG_RECLAIM, NULL,
                           NULL, 0, 0))
        return false;
    p->reclaim_sequence = floor;
    p->reclaim_busy = true;
    return true;
}

/* STOREs since the last one that stored entries, before a tail moves: fewer
 * would move it again and again without freeing anything. The reserve's other
 * records pay for the two checkpoints. A TRUNCATE without entries needs none of
 * them: it leaves the records of those it removed behind the tail, so a move
 * frees something at once, and the move's own STOREs use it up. Nor does the
 * first move after a start, which may have lost such a TRUNCATE, but only a
 * transfer that lacks room for the next entry begins that one: it stores
 * nothing that would count to 8, and any other replica needn't pay for a move
 * that a crash cuts short (decisions/uncommitted-tail-moves). */
enum { MOVE_AFTER = 8 };

/* Whether a piece of a move may go out: every entry is written, no STORE is
 * out, and no transfer compares or stores a chunk. */
static bool move_ready(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->written_end == p->log_end &&
           v->status.stored_sequence + 1 == p->next_sequence &&
           !vsr_transition_storing(v);
}

/* Whether a short replica has nothing to apply, capture, publish or trim: its
 * log holds only entries above the stored commitment, and at least one. */
static bool move_due(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return (p->boot == BOOT_READY || p->boot == BOOT_RECOVER) &&
           v->status.state != VSR_STATE_RETIRED && !p->stopped &&
           vsr_protocol_short(v) && p->log_begin > p->stable_commit &&
           p->desired_commit <= p->stable_commit &&
           p->written_end > p->log_begin && !p->application_busy &&
           !p->results_pending && !vsr_checkpoint_busy(v) &&
           (v->status.role != VSR_MEMBER_FULL ||
            v->status.applied >= p->stable_commit) &&
           (p->truncate_sequence > p->entry_sequence ||
            (p->start_move && vsr_transition_starves(v)) ||
            p->next_sequence - 1 - p->entry_sequence >= MOVE_AFTER);
}

/* A tail that nobody commits moves to the end of the log
 * (decisions/uncommitted-tail-moves): each of its entries keeps the slot of its
 * record and every later one, and with nothing to apply or capture only a
 * second record of each lets those slots free. One STORE at a time names the
 * next entries again, as many as one APPEND takes. A move covers the ops the
 * log held when it began, and goes on where it stood after a view change. It
 * ends before an entry that was replaced meanwhile, skips one that was
 * committed, and stops once the replica has room. */
static bool move_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->move_end != 0 && !vsr_protocol_short(v))
        p->move_end = 0;
    if (p->move_end == 0) {
        if (!move_due(v) || !move_ready(v))
            return false;
        p->move_next = p->log_begin;
        p->move_end = p->written_end;
    }
    uint64_t first = p->move_next;
    if (first < p->log_begin)
        first = p->log_begin;
    if (first <= p->stable_commit)
        first = p->stable_commit + 1;
    if (p->move_end > p->written_end)
        p->move_end = p->written_end;
    if (first >= p->move_end) {
        p->move_end = 0;
        return false;
    }
    p->move_next = first;
    if (!move_ready(v))
        return false;
    if (vsr_protocol_log_find(v, first) == NULL)
        return vsr_protocol_load_log(v, first, p->move_end);
    if (p->next_sequence == UINT64_MAX) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return true;
    }
    struct vsr_transaction *t = transaction(p, p->next_sequence);
    if (t->sequence != 0)
        return false;
    struct vsr_operation *op =
        vsr_operation_acquire(v, VSR_OP_STORE, 0, VSR_TAG_STORE, 0);
    if (op == NULL)
        return false;
    uint32_t count = 0;
    uint64_t bytes = 0;
    while (first + count < p->move_end &&
           count < v->options.limits.batch_entries) {
        const struct vsr_log_slot *s = vsr_protocol_log_find(v, first + count);
        if (s == NULL)
            break;
        uint64_t payload = entry_payload(&s->entry);
        if (payload > v->options.limits.message_bytes - bytes ||
            !vsr_operation_hold(v, op, s->lease))
            break;
        bytes += payload;
        p->batch[count++] = s->entry;
    }
    if (count == 0) {
        vsr_operation_abort(v, op);
        return false;
    }
    struct vsr_change change = {VSR_STORE_APPEND, count, first, p->batch};
    struct vsr_store store = {p->next_sequence, &change, 1, 0};
    if (vsr_operation_copy(op, &store) != VSR_OK) {
        vsr_operation_abort(v, op);
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return true;
    }
    *t = (struct vsr_transaction){
        p->next_sequence, p->written_end, 0, 0, 0, v->now, false, false, false};
    p->entry_sequence = p->next_sequence++;
    p->start_move = false;
    p->move_next = first + count;
    vsr_operation_publish(v, op);
    return true;
}

bool vsr_protocol_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (boot_poll(v))
        return true;
    if (p->results_pending && p->results_sequence != 0 &&
        p->results_sequence <= v->status.stored_sequence) {
        p->results_pending = false;
        vsr_lease_release(v, p->results_lease);
        p->results_lease = VSR_INDEX_NONE;
        return true;
    }
    if (p->log_end - p->written_end < v->options.limits.batch_entries) {
        for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i)
            if (p->routes[i].state == VSR_ROUTE_DECIDE &&
                decide_route(v, &p->routes[i]))
                return true;
    }
    if (store_poll(v))
        return true;
    if (sync_poll(v))
        return true;
    if (vsr_extension_poll(v))
        return true;
    if (commit_poll(v))
        return true;
    if (p->rebase_sequence == 0 && p->notified_commit < p->stable_commit &&
        vsr_transition_notifies(v)) {
        uint64_t next = p->notified_commit + 1;
        if (next < p->readable_begin) {
            /* A checkpoint already covers the compacted prefix: a TRIM
             * follows a durable publication, and a RESTORE stores its
             * own checkpoint, whether or not either is durable yet. */
            p->notified_commit = p->readable_begin - 1;
            return true;
        }
        struct vsr_log_slot *s = vsr_protocol_log_find(v, next);
        if (s == NULL) {
            if (vsr_protocol_load_log(v, next, p->stable_commit + 1))
                return true;
        } else {
            p->notified_commit = next;
            vsr_extension_committed(v, &s->entry);
            return true;
        }
    }
    if (routes_poll(v))
        return true;
    if (apply_poll(v))
        return true;
    if (network_poll(v))
        return true;
    if (move_poll(v))
        return true;
    /* Cache pressure cannot consume the completion/proposal progress reserve.
     * Eviction is safe once the entry's STORE has completed and the indexed
     * store holds it, even before SYNC or APPLY. */
    if (v->lease_free_count <= v->reserved_leases + 2u ||
        vsr_protocol_available_bytes(v) < v->progress_bytes) {
        for (uint32_t i = 0; i < v->options.limits.log_cache_entries; ++i) {
            struct vsr_log_slot *s = &p->log[i];
            if (s->used && s->sequence != 0 &&
                s->sequence <= v->status.stored_sequence) {
                log_release(v, s);
                return true;
            }
        }
    }
    return reclaim_poll(v);
}

/* Whether entries wait to be stored and store_poll could issue their STORE: a
 * transaction slot and an operation are free, or the sequences have run out. */
static bool append_possible(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->written_end < p->log_end &&
           (p->next_sequence == UINT64_MAX ||
            (p->transactions[p->next_sequence % p->transaction_capacity]
                     .sequence == 0 &&
             vsr_operation_available(v, VSR_OP_STORE, 0)));
}

enum { WAITING_KINDS = 4 };

/* The onset of each flag, bit i of enum vsr_waiting, from what the trackers
 * hold. The oldest STORE not yet safe is the next one past safe_sequence, as
 * transactions turn safe in order; the oldest LOAD heads the runtime's list of
 * LOADs. Both are constant time. */
static void waiting_onsets(const struct vsr *v, uint64_t onsets[WAITING_KINDS])
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const uint64_t unsafe = p->safe_sequence + 1;
    onsets[0] = waiting_onset(
        v, unsafe < p->next_sequence
               ? p->transactions[unsafe % p->transaction_capacity].emitted
               : VSR_NO_DEADLINE);
    onsets[1] = waiting_onset(v, vsr_operation_oldest_load(v));
    onsets[2] =
        waiting_onset(v, p->room_failed ? p->room_since : VSR_NO_DEADLINE);
    onsets[3] = waiting_onset(v, p->quorum_since);
}

void vsr_protocol_history_status(struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    v->status.restart = VSR_VIEW_RESTART(p->last_normal_view);
    v->status.survived = p->survived;
}

/* Sets v->status.waiting (docs/vsr-api.md). A replica that does no protocol
 * work waits for nothing. */
void vsr_protocol_waiting(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    uint32_t waiting = 0;
    const uint32_t state = v->status.state;
    if (v->protocol_quiesced || v->stopping || state == VSR_STATE_FAILED ||
        state == VSR_STATE_RETIRED || state == VSR_STATE_STOPPING ||
        state == VSR_STATE_STOPPED) {
        p->room_since = p->quorum_since = VSR_NO_DEADLINE;
        p->room_failed = false;
    } else {
        if (entries_left(v) != 0) {
            p->room_since = VSR_NO_DEADLINE;
            p->room_failed = false;
        } else if (p->room_since == VSR_NO_DEADLINE) {
            p->room_since = v->now;
            p->room_failed = false;
        }
        if (state != VSR_STATE_NORMAL ||
            v->status.primary != v->options.replica ||
            p->stable_end - 1 <= p->desired_commit) {
            p->quorum_since = VSR_NO_DEADLINE;
        } else if (p->quorum_since == VSR_NO_DEADLINE ||
                   p->quorum_commit != p->desired_commit) {
            p->quorum_since = v->now;
            p->quorum_commit = p->desired_commit;
        }
        uint64_t onsets[WAITING_KINDS];
        waiting_onsets(v, onsets);
        for (uint32_t i = 0; i < WAITING_KINDS; ++i)
            if (v->time_set && onsets[i] <= v->now)
                waiting |= 1u << i;
    }
    if (waiting != v->status.waiting) {
        v->status.waiting = waiting;
        vsr_changed(v);
    }
}

bool vsr_protocol_aside(const struct vsr *v)
{
    return (v->status.waiting &
            (VSR_WAITING_STORE | VSR_WAITING_LOAD | VSR_WAITING_ROOM)) != 0;
}

void vsr_protocol_checkpoint_failed(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->room_since != VSR_NO_DEADLINE)
        p->room_failed = true;
}

void vsr_protocol_checkpoint_published(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->room_since != VSR_NO_DEADLINE)
        p->room_since = v->now;
    p->room_failed = false;
}

/* Each timer counts only while something would act on it, were it to expire
 * now (docs/design/decisions/deadline-means-work.md). Every TIME past the
 * heartbeat and the peers' retries re-arms them, in any state. A waiting
 * flag's onset counts while its cause holds and the flag isn't set: reaching
 * it changes the status. */
uint64_t vsr_protocol_deadline(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    uint64_t next = p->heartbeat_at;
    uint64_t onsets[WAITING_KINDS];
    waiting_onsets(v, onsets);
    for (uint32_t i = 0; i < WAITING_KINDS; ++i)
        if ((v->status.waiting & (1u << i)) == 0 && onsets[i] < next)
            next = onsets[i];
    if (p->append_at < next && append_possible(v))
        next = p->append_at;
    for (uint32_t i = 0; i < p->current.count; ++i)
        if (p->peers[i].retry_at < next)
            next = p->peers[i].retry_at;
    for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i)
        if (awaits_round(v, &p->routes[i])) {
            const uint64_t busy = waiting_onset(v, p->routes[i].asked_at);
            if (busy < next)
                next = busy;
        }
    uint64_t extension = vsr_extension_deadline(v);
    return extension < next ? extension : next;
}

void vsr_protocol_stop(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->stopped)
        return;
    p->stopped = true;
    vsr_extension_stop(v);
    for (uint32_t i = 0; i < v->options.limits.pending_requests; ++i)
        route_release(v, &p->routes[i]);
    for (uint32_t i = 0; i < v->options.limits.log_cache_entries; ++i)
        log_release(v, &p->log[i]);
    vsr_lease_release(v, p->results_lease);
    p->results_lease = VSR_INDEX_NONE;
}
