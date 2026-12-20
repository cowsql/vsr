#include "config.h"

#include "checked.h"
#include "checkpoint.h"
#include "epochs.h"
#include "extension.h"
#include "shapes.h"
#include "transition.h"

#include <stdalign.h>
#include <string.h>

enum { EPOCH_SEND = VSR_TAG_EPOCH_FIRST, EPOCH_FINAL_SEND };
enum epoch_stage {
    EPOCH_IDLE,
    EPOCH_NEW_FENCE,
    EPOCH_FENCE,
    EPOCH_CATCHUP,
    EPOCH_INSTALL_WAIT,
    EPOCH_INSTALLED,
    EPOCH_STEADY_WAIT,
    EPOCH_LEAVE
};

struct vsr_epochs {
    unsigned char started[VSR_MAX_MEMBERS];
    const struct vsr_epoch *pending;
    struct vsr_epoch pending_epoch;
    struct vsr_membership pending_current;
    struct vsr_membership pending_previous;
    struct vsr_member pending_members[VSR_MAX_MEMBERS];
    struct vsr_member pending_previous_members[VSR_MAX_MEMBERS];
    /* The epoch of the last persist_phase, its phase ahead of the protocol's
     * while issued is set. */
    struct vsr_epoch record;
    uint64_t pending_peer;
    uint64_t pending_view;
    uint64_t learner;
    uint64_t sequence;
    uint64_t peer;
    uint64_t retry_at;
    uint64_t epoch;
    uint64_t cursor;
    /* The old primary's final notices, indexed by the previous membership.
     * These are best effort and need not be reconstructed on restart. */
    uint64_t final_view;
    uint64_t final_at;
    uint64_t final_first[VSR_MAX_MEMBERS];
    uint32_t final_wait;
    uint32_t final_busy;
    uint32_t stage;
    uint32_t sends;
    bool issued;
    bool installed;
    bool transferring;
    bool announce;
    bool promise;
    bool guard;
    /* The next epoch's boundary committed in this one: evidence that this
     * handoff completed, standing in for promises still outstanding. */
    bool successor;
};

static struct vsr_epochs *epochs(struct vsr *v)
{
    return ((struct vsr_extension *)vsr_protocol(v)->extension)->epochs;
}
static const struct vsr_epochs *epochs_const(const struct vsr *v)
{
    return ((const struct vsr_extension *)vsr_protocol_const(v)->extension)
        ->epochs;
}

int vsr_epochs_size(const struct vsr_options *o, size_t *size,
                    size_t *alignment)
{
    (void)o;
    *alignment = alignof(max_align_t);
    *size = sizeof(struct vsr_epochs);
    return VSR_OK;
}

void vsr_epochs_init(struct vsr *v, void *memory, size_t size)
{
    (void)size;
    struct vsr_epochs *e = memory;
    ((struct vsr_extension *)vsr_protocol(v)->extension)->epochs = e;
    e->retry_at = VSR_NO_DEADLINE;
}

static uint32_t member_role(const struct vsr_membership *membership,
                            uint64_t id)
{
    if (membership == NULL)
        return VSR_MEMBER_NONE;
    uint32_t index = vsr_member_index(membership, id);
    return index == VSR_INDEX_NONE ? VSR_MEMBER_NONE
                                   : membership->members[index].role;
}

/* A JOIN replica that belongs to neither group of the current handoff. It
 * warms without a vote or a retention obligation and is never a donor. */
static bool learner(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->self == VSR_INDEX_NONE &&
           member_role(p->epoch.previous, v->options.replica) ==
               VSR_MEMBER_NONE;
}

/* A later committed epoch names this replica in neither group, though its own
 * configuration does, as a member or as one that the last handoff removed. Some
 * group without it holds the whole history, so nobody needs it any more. */
static bool left_out(const struct vsr *v, const struct vsr_epoch *later)
{
    return !learner(v) &&
           member_role(later->current, v->options.replica) == VSR_MEMBER_NONE &&
           member_role(later->previous, v->options.replica) == VSR_MEMBER_NONE;
}

/* The local replica is an installed member of the current epoch: it owes
 * EPOCH_STARTED to both groups, and its promised coverage is already
 * recoverable and retained. */
static bool foreign_history(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return VSR_VIEW_RESTART(v->status.view) >
           VSR_VIEW_RESTART(p->last_normal_view);
}

static bool promised(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct vsr_epochs *e = epochs_const(v);
    return !foreign_history(v) && e->installed && p->self != VSR_INDEX_NONE &&
           e->epoch == p->current.epoch;
}

static void protect(struct vsr *v)
{
    struct vsr_epochs *e = epochs(v);
    if (!e->guard) {
        vsr_checkpoint_guard(v, true);
        e->guard = true;
    }
}

static uint64_t donor(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    if (p->epoch.previous != NULL) {
        for (uint32_t i = 0; i < p->previous.count; ++i)
            if (p->previous.members[i].role == VSR_MEMBER_FULL &&
                p->previous.members[i].id != v->options.replica)
                return p->previous.members[i].id;
    }
    for (uint32_t i = 0; i < p->current.count; ++i)
        if (p->current.members[i].role == VSR_MEMBER_FULL &&
            p->current.members[i].id != v->options.replica)
            return p->current.members[i].id;
    return 0;
}

static bool stable_configuration(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return !p->hard_dirty && p->safe_sequence >= p->hard_sequence &&
           p->stable_commit >= p->epoch.boundary &&
           p->stable_end > p->epoch.boundary;
}

static bool locally_installed(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    if (!stable_configuration(v) || vsr_transition_busy(v))
        return false;
    if (v->status.role == VSR_MEMBER_FULL)
        return v->status.applied >= p->epoch.boundary &&
               p->clients_stored >= p->epoch.boundary && !p->results_pending;
    /* Whatever the previous epoch made of it, this replica has no application
     * state that could reach the boundary. The new group may ask for one. */
    return member_role(&p->current, v->options.replica) != VSR_MEMBER_FULL;
}

static bool quorum_ready(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct vsr_epochs *e = epochs_const(v);
    uint32_t votes = 0, full = 0;
    for (uint32_t i = 0; i < p->current.count; ++i) {
        if (!e->started[i])
            continue;
        votes++;
        if (p->current.members[i].role == VSR_MEMBER_FULL)
            full++;
    }
    return votes >= p->current.count - p->current.faults &&
           full >= p->current.faults + 1;
}

static void arm(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    memset(e->started, 0, sizeof(e->started));
    e->epoch = p->current.epoch;
    e->sequence = 0;
    e->issued = false;
    e->installed = false;
    e->transferring = false;
    e->announce = true;
    e->promise = false;
    e->learner = 0;
    e->cursor = 0;
    e->final_wait = e->final_busy = 0;
    e->final_at = VSR_NO_DEADLINE;
    e->peer = donor(v);
    e->stage = EPOCH_FENCE;
    e->successor = false;
    /* A descriptor still waiting for its fence describes at most this
     * epoch; a later one is learned again from the peers' redirects. */
    e->pending = NULL;
    e->retry_at = vsr_after(v, v->options.retry_ns);
    protect(v);
}

/* Nothing is left to do in this epoch. */
static void settle(struct vsr *v)
{
    struct vsr_epochs *e = epochs(v);
    e->stage = EPOCH_IDLE;
    e->retry_at = VSR_NO_DEADLINE;
    if (e->guard) {
        vsr_checkpoint_guard(v, false);
        e->guard = false;
    }
    vsr_changed(v);
}

static void enter(struct vsr *v, const struct vsr_epoch *epoch, uint64_t view)
{
    struct vsr_protocol *p = vsr_protocol(v);
    /* The boundary has been authenticated as committed, but local catch-up
     * is separate. No voter/leader path remains enabled after this fence.
     * Commitment can be learned from any state, including VIEW_CHANGE: the
     * quorum was collected in the old epoch, whose rounds end here. A replica
     * that already holds the complete history through the boundary then
     * installs directly, exactly as it would from NORMAL. */
    v->status.state = VSR_STATE_TRANSITIONING;
    const uint64_t latest = view > v->status.view ? view : v->status.view;
    const uint32_t restart = VSR_VIEW_RESTART(latest);
    v->status.view = VSR_VIEW_FIRST(restart);
    p->last_normal_view = VSR_VIEW_FIRST(VSR_VIEW_RESTART(p->last_normal_view));
    vsr_transition_epoch_entered(v);
    vsr_protocol_configuration(v, epoch);
    p->epoch.phase = VSR_EPOCH_TRANSFERRING;
    arm(v);
    vsr_changed(v);
}

static void begin(struct vsr *v, const struct vsr_epoch *epoch, uint64_t peer,
                  uint64_t view)
{
    struct vsr_protocol *p = vsr_protocol(v);
    enter(v, epoch, view);
    p->replay = v->status.role == VSR_MEMBER_FULL && !foreign_history(v);
    if (peer != 0 && (member_role(&p->current, peer) == VSR_MEMBER_FULL ||
                      member_role(p->epoch.previous, peer) == VSR_MEMBER_FULL))
        epochs(v)->peer = peer;
    if (p->stable_commit >= epoch->boundary && p->stable_end > epoch->boundary)
        p->hard_dirty = true;
}

/* Records the epoch that left this replica out. It copies none of its history:
 * every record from here on says RETIRED, whatever the local commitment. */
static void leave(struct vsr *v, const struct vsr_epoch *epoch, uint64_t view)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    enter(v, epoch, view);
    p->replay = false;
    p->hard_dirty = true;
    /* A replica without a store learned this with only its seed. */
    if (p->next_sequence == 1 && v->status.stored_sequence == 0)
        p->identity_pending = true;
    e->stage = EPOCH_LEAVE;
    e->retry_at = VSR_NO_DEADLINE;
}

void vsr_epochs_committed(struct vsr *v, const struct vsr_entry *entry)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (entry->type != VSR_REQUEST_RECONFIGURE ||
        entry->epoch != p->current.epoch)
        return;
    const struct vsr_membership *next = entry->body;
    if (next->epoch != p->current.epoch + 1) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return;
    }
    if (p->epoch.phase != VSR_EPOCH_STEADY) {
        /* The primary admitted this boundary only after its own STEADY, so
         * the handoff into the current epoch necessarily completed: a later
         * committed epoch establishes STEADY without the promises still
         * outstanding here. A backup commits it before collecting them
         * because promise collection is independent of the view, and a
         * transfer can copy it from a donor whose notification lags. A
         * member or learner finishes the handoff locally and enters the
         * next epoch; a removed donor retires through this evidence rather
         * than following a group it does not belong to. */
        if (p->self == VSR_INDEX_NONE && !learner(v)) {
            epochs(v)->successor = true;
            return;
        }
        uint32_t role = member_role(&p->current, v->options.replica);
        if (role != VSR_MEMBER_NONE) {
            v->status.role = role;
            if (role == VSR_MEMBER_WITNESS)
                v->status.applied = 0;
        }
    }
    /* The old primary will still send this commitment in the old envelope,
     * but not until the new descriptor and history are safe. Save what the
     * send needs before enter discards the old peer table. */
    const uint64_t old_view = v->status.view;
    uint64_t first[VSR_MAX_MEMBERS];
    uint32_t wait = 0, busy = 0;
    if (v->status.state == VSR_STATE_NORMAL &&
        v->status.primary == v->options.replica) {
        for (uint32_t i = 0; i < p->current.count; ++i) {
            if (i == p->self)
                continue;
            const uint32_t bit = UINT32_C(1) << i;
            const struct vsr_peer *peer = &p->peers[i];
            first[i] = peer->prepared + 1;
            wait |= bit;
            if (peer->sending)
                busy |= bit;
        }
    }
    /* Configuration copying must preserve the old current array before it is
     * overwritten. The caller's entry graph remains pinned through this hook. */
    p->previous = p->current;
    memcpy(p->previous_members, p->current.members,
           vsr_shape_members_size(p->current.count));
    p->previous.members = p->previous_members;
    struct vsr_epoch epoch = {next, &p->previous, entry->op,
                              VSR_EPOCH_TRANSFERRING, 0};
    begin(v, &epoch, 0, old_view);
    struct vsr_epochs *e = epochs(v);
    e->final_view = old_view;
    e->final_wait = wait;
    e->final_busy = busy;
    for (uint32_t i = 0; i < p->previous.count; ++i)
        if ((wait & (UINT32_C(1) << i)) != 0)
            e->final_first[i] = first[i];
}

bool vsr_epochs_ready(const struct vsr *v, uint64_t target)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return target == 0 || target < p->current.epoch ||
           (target == p->current.epoch && p->epoch.phase == VSR_EPOCH_STEADY &&
            stable_configuration(v));
}

bool vsr_epochs_apply_allowed(const struct vsr *v,
                              const struct vsr_entry *entry)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    uint32_t role = member_role(&p->current, v->options.replica);
    uint32_t previous = member_role(p->epoch.previous, v->options.replica);
    if (role != VSR_MEMBER_FULL &&
        (role == VSR_MEMBER_WITNESS || previous == VSR_MEMBER_FULL) &&
        entry->op > p->epoch.boundary)
        return false;
    if (entry->op == p->epoch.boundary && epochs_const(v)->final_wait != 0)
        return false;
    if (entry->type == VSR_REQUEST_CHECK_EPOCH &&
        !vsr_epochs_ready(v,
                          ((const struct vsr_check_epoch *)entry->body)->epoch))
        return false;
    return true;
}

void vsr_epochs_recovered(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (p->current.epoch == 0 || p->epoch.phase == VSR_EPOCH_STEADY ||
        v->status.state == VSR_STATE_RETIRED)
        return;
    arm(v);
    if (p->epoch.phase == VSR_EPOCH_INSTALLED)
        epochs(v)->stage = EPOCH_CATCHUP;
}

void vsr_epochs_discovered(struct vsr *v)
{
    arm(v);
    epochs(v)->transferring = true;
    epochs(v)->stage = EPOCH_CATCHUP;
}

bool vsr_epochs_waiting(const struct vsr *v)
{
    return epochs_const(v)->pending != NULL;
}

void vsr_epochs_restart_changed(struct vsr *v)
{
    struct vsr_epochs *e = epochs(v);
    memset(e->started, 0, sizeof(e->started));
    e->learner = 0;
    e->installed = e->announce = e->promise = false;
}

bool vsr_epochs_publishing_history(const struct vsr *v)
{
    return epochs_const(v)->stage == EPOCH_INSTALL_WAIT &&
           vsr_transition_epoch_history(v, NULL);
}

bool vsr_epochs_settling(const struct vsr *v)
{
    const struct vsr_epochs *e = epochs_const(v);
    return e->issued && e->record.phase == VSR_EPOCH_STEADY;
}

void vsr_epochs_issued(const struct vsr *v, struct vsr_hard_state *hard)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct vsr_epochs *e = epochs_const(v);
    if (e->stage == EPOCH_LEAVE) {
        hard->state = VSR_HARD_RETIRED;
        return;
    }
    if (!e->issued)
        return;
    hard->epoch = &e->record;
    const uint32_t role = member_role(&p->current, v->options.replica);
    if (e->record.phase == VSR_EPOCH_INSTALLED) {
        /* A member may vote from here on, but not once it knows that the epoch
         * is over. */
        if (role != VSR_MEMBER_NONE && !vsr_epochs_waiting(v))
            hard->state = VSR_HARD_NORMAL;
    } else if (role != VSR_MEMBER_NONE)
        hard->role = role;
    else
        /* A removed donor retires. A learner records the nonvoting warm-up
         * state so a restart resumes discovery instead of a removal tombstone. */
        hard->state = learner(v) ? VSR_HARD_RECOVERING : VSR_HARD_RETIRED;
}

void vsr_epochs_normal(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    if (p->current.epoch == 0)
        return;
    if (p->epoch.phase == VSR_EPOCH_STEADY) {
        /* Recovered STEADY members retain their handoff promise and must answer
         * an installed peer that lost the earlier EPOCH_STARTED delivery. */
        e->epoch = p->current.epoch;
        e->installed = p->self != VSR_INDEX_NONE;
        e->stage = EPOCH_IDLE;
        return;
    }
    if (e->epoch != p->current.epoch)
        arm(v);
    if (p->epoch.phase == VSR_EPOCH_INSTALLED && locally_installed(v)) {
        e->installed = true;
        e->stage = EPOCH_INSTALLED;
        e->promise = p->self != VSR_INDEX_NONE;
        e->announce = true;
        e->cursor = 0;
        if (p->self != VSR_INDEX_NONE)
            e->started[p->self] = 1;
    }
}

int vsr_epochs_event(struct vsr *v, const struct vsr_event *event,
                     uint32_t lease, bool *handled)
{
    (void)lease;
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    *handled = false;
    if (event->type == VSR_EVENT_TIME) {
        if (e->stage != EPOCH_IDLE && e->stage != EPOCH_LEAVE &&
            (e->retry_at == VSR_NO_DEADLINE || v->now >= e->retry_at)) {
            e->announce = true;
            e->promise = e->installed && p->self != VSR_INDEX_NONE;
            e->cursor = 0;
            e->retry_at = vsr_after(v, v->options.retry_ns);
        }
        return VSR_OK;
    }
    if (event->type != VSR_EVENT_MESSAGE)
        return VSR_OK;
    const struct vsr_message *message = event->data;
    if (message->type != VSR_MSG_START_EPOCH &&
        message->type != VSR_MSG_NEW_EPOCH &&
        message->type != VSR_MSG_EPOCH_STARTED)
        return VSR_OK;
    *handled = true;
    if (!vsr_id_equal(message->cluster, v->options.cluster) ||
        message->from == v->options.replica || e->stage == EPOCH_LEAVE)
        return VSR_OK;
    const uint32_t known = VSR_VIEW_RESTART(v->status.view);
    const uint32_t told = VSR_VIEW_RESTART(message->view);
    const bool older_epoch = message->epoch < p->current.epoch;
    if ((told < known &&
         (!older_epoch || message->type != VSR_MSG_START_EPOCH)) ||
        (told > known && older_epoch))
        return VSR_OK;
    if (message->type == VSR_MSG_EPOCH_STARTED) {
        if (told > known) {
            if (message->epoch == p->current.epoch &&
                message->number == p->epoch.boundary)
                vsr_transition_observe_restart(v, message);
            return VSR_OK;
        }
        if (message->epoch != p->current.epoch ||
            message->number != p->epoch.boundary ||
            e->epoch != p->current.epoch)
            return VSR_OK;
        uint32_t i = vsr_member_index(&p->current, message->from);
        if (i != VSR_INDEX_NONE && i != p->self)
            e->started[i] = 1;
        return VSR_OK;
    }
    const struct vsr_epoch *epoch = message->body;
    if (epoch->current->epoch < p->current.epoch) {
        /* The sender still waits for promises or history of its epoch, and
         * whoever owed them has moved on. This epoch proves that handoff. */
        if (message->type == VSR_MSG_START_EPOCH)
            vsr_transition_redirect(v, message->from);
        return VSR_OK;
    }
    if (epoch->current->epoch == p->current.epoch) {
        if (!vsr_membership_equal(epoch->current, &p->current) ||
            epoch->boundary != p->epoch.boundary)
            return VSR_OK;
        if (told > known) {
            vsr_transition_observe_restart(v, message);
            return VSR_OK;
        }
        if (member_role(&p->current, message->from) == VSR_MEMBER_NONE &&
            member_role(p->epoch.previous, message->from) == VSR_MEMBER_NONE) {
            /* An authenticated learner outside both groups collects the
             * same promises as a member. Answering it only retransmits a
             * promise this replica already made to both groups; it creates
             * no vote and no further retention obligation. */
            if (promised(v))
                e->learner = message->from;
            return VSR_OK;
        }
        if (promised(v))
            e->promise = true;
        return VSR_OK;
    }
    /* Under the authenticated crash-only model a known current/seed member
     * can report a later committed configuration even after intermediate
     * descriptors have been compacted. This grants metadata knowledge only:
     * the receiver fences the old epoch first when it lacks the boundary,
     * and stays TRANSFERRING until the complete prefix is checked. One that
     * the descriptor leaves out needs no prefix, but ends its old epoch alike. */
    if (epoch->previous == NULL ||
        (member_role(&p->current, message->from) == VSR_MEMBER_NONE &&
         member_role(v->options.seed, message->from) == VSR_MEMBER_NONE) ||
        (epoch->current->epoch == p->current.epoch + 1 &&
         !vsr_membership_equal(epoch->previous, &p->current)))
        return VSR_OK;
    const bool foreign = told > VSR_VIEW_RESTART(p->last_normal_view);
    if (vsr_epochs_publishing_history(v) ||
        vsr_transition_publishing_history(v))
        return VSR_OK;
    if (!foreign && epoch->boundary < p->stable_commit) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return VSR_OK;
    }
    if (foreign || p->stable_commit < epoch->boundary ||
        p->stable_end <= epoch->boundary || left_out(v, epoch)) {
        if (e->pending != NULL)
            return VSR_OK;
        e->pending_current = *epoch->current;
        memcpy(e->pending_members, epoch->current->members,
               vsr_shape_members_size(epoch->current->count));
        e->pending_current.members = e->pending_members;
        e->pending_previous = *epoch->previous;
        memcpy(e->pending_previous_members, epoch->previous->members,
               vsr_shape_members_size(epoch->previous->count));
        e->pending_previous.members = e->pending_previous_members;
        e->pending_epoch = *epoch;
        e->pending_epoch.current = &e->pending_current;
        e->pending_epoch.previous = &e->pending_previous;
        e->pending = &e->pending_epoch;
        e->pending_peer = message->from;
        e->pending_view = message->view;
        /* A later committed epoch makes the old notices unnecessary. */
        e->final_wait = 0;
        e->stage = EPOCH_NEW_FENCE;
        v->status.state = VSR_STATE_RECOVERING;
        protect(v);
        vsr_changed(v);
    } else
        begin(v, epoch, message->from, message->view);
    return VSR_OK;
}

/* A learner that discovered its epoch while the boundary was still ahead of
 * it recorded the descriptor as TRANSFERRING. Once warm-up has carried it
 * through the boundary it installs like a member and collects the group's
 * promises, since only STEADY makes it admissible. */
static bool learner_installs(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    if (v->status.state != VSR_STATE_WARMING ||
        p->epoch.phase != VSR_EPOCH_TRANSFERRING || !learner(v) ||
        vsr_transition_busy(v) || !stable_configuration(v))
        return false;
    v->status.state = VSR_STATE_TRANSITIONING;
    arm(v);
    vsr_changed(v);
    return true;
}

static bool persist_phase(struct vsr *v, bool steady)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    if (p->next_sequence != p->safe_sequence + 1 || p->hard_dirty)
        return false;
    e->record = p->epoch;
    e->record.phase = steady ? VSR_EPOCH_STEADY : VSR_EPOCH_INSTALLED;
    e->issued = true; /* vsr_epochs_issued says what the phase brings. */
    struct vsr_hard_state hard;
    vsr_protocol_hard(v, &hard);
    const bool foreign = !steady && vsr_transition_epoch_history(v, &hard);
    if (!steady && p->self != VSR_INDEX_NONE)
        hard.last_normal_view = hard.view;
    struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    if (!vsr_protocol_store(v, &change, 1, NULL, 0, p->written_end,
                            p->stable_commit, 0, &e->sequence)) {
        e->issued = false;
        return false;
    }
    /* Memory has this at once: an offer waits until the record is safe. */
    if (!foreign)
        p->last_normal_view = hard.last_normal_view;
    p->hard_sequence = e->sequence;
    e->stage = steady ? EPOCH_STEADY_WAIT : EPOCH_INSTALL_WAIT;
    return true;
}

static bool send_epoch(struct vsr *v, uint64_t peer, uint32_t type)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    bool announce = type == VSR_MSG_START_EPOCH;
    struct vsr_message message = {v->options.cluster,
                                  p->current.epoch,
                                  v->status.view,
                                  v->options.replica,
                                  type,
                                  0,
                                  p->epoch.boundary,
                                  announce ? &p->epoch : NULL};
    if (!vsr_protocol_emit(v, VSR_OP_SEND, peer, EPOCH_SEND, &message, NULL, 0,
                           0))
        return false;
    e->sends++;
    return true;
}

static bool send_announcements(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    if (foreign_history(v) || !stable_configuration(v))
        return false;
    if (e->learner != 0) {
        /* One slot suffices: a learner retransmits START_EPOCH until STEADY,
         * so a reply lost to a concurrent learner is requested again. */
        if (promised(v) && !send_epoch(v, e->learner, VSR_MSG_EPOCH_STARTED))
            return false;
        e->learner = 0;
        return true;
    }
    if (!e->announce && !e->promise)
        return false;
    uint64_t total = (uint64_t)p->current.count + p->previous.count;
    while (e->cursor < total) {
        uint64_t index = e->cursor;
        uint64_t peer = index < p->current.count
                            ? p->current.members[index].id
                            : p->previous.members[index - p->current.count].id;
        if (peer == v->options.replica) {
            e->cursor++;
            continue;
        }
        if (!send_epoch(v, peer,
                        e->announce ? VSR_MSG_START_EPOCH
                                    : VSR_MSG_EPOCH_STARTED))
            return false;
        e->cursor++;
        return true;
    }
    e->cursor = 0;
    if (e->announce)
        e->announce = false;
    else
        e->promise = false;
    return true;
}

/* Keep one old normal SEND per peer. A stuck SEND gives way at the one
 * shared deadline; a peer merely waiting for a slot is not skipped. */
static bool send_final_commits(struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    struct vsr_epochs *e = epochs(v);
    if (!stable_configuration(v))
        return false;
    if (e->final_at == VSR_NO_DEADLINE)
        e->final_at = vsr_after(v, v->options.retry_ns);
    for (uint32_t i = 0; i < p->previous.count; ++i) {
        const uint32_t bit = UINT32_C(1) << i;
        if ((e->final_wait & bit) == 0)
            continue;
        if ((e->final_busy & bit) != 0) {
            if (e->final_at > v->now)
                continue;
        } else if (!vsr_protocol_final_commit(v, p->previous.members[i].id,
                                              e->final_view, e->final_first[i],
                                              EPOCH_FINAL_SEND)) {
            return false;
        }
        e->final_wait &= ~bit;
        return true;
    }
    return false;
}

bool vsr_epochs_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_epochs *e = epochs(v);
    if (v->status.state == VSR_STATE_RETIRED)
        return false;
    if (e->final_wait != 0)
        return send_final_commits(v);
    if (e->stage == EPOCH_IDLE)
        return learner_installs(v) || send_announcements(v);
    if (e->stage == EPOCH_NEW_FENCE) {
        if ((VSR_VIEW_RESTART(e->pending_view) >
                 VSR_VIEW_RESTART(p->last_normal_view) ||
             p->stable_commit < e->pending->boundary) &&
            !vsr_transition_epoch_fence(v))
            return false;
        const struct vsr_epoch *epoch = e->pending;
        uint64_t peer = e->pending_peer;
        e->pending = NULL;
        if (left_out(v, epoch))
            leave(v, epoch, e->pending_view);
        else
            begin(v, epoch, peer, e->pending_view);
        return true;
    }
    if (e->stage == EPOCH_LEAVE) {
        if (p->hard_dirty || p->safe_sequence < p->hard_sequence)
            return false;
        v->status.state = VSR_STATE_RETIRED;
        settle(v);
        return true;
    }
    if (e->stage == EPOCH_FENCE) {
        /* Missing state requires quorum recovery, and a membership learned
         * meanwhile does not change that: a member of a group with f > 0
         * restarts the recovery in this epoch, whatever history is locally
         * present, and hands over the installation like the single-donor
         * transfer below. */
        if (vsr_transition_epoch_recover(v)) {
            e->transferring = true;
            e->stage = EPOCH_CATCHUP;
            return true;
        }
        if (foreign_history(v) || p->stable_commit < p->epoch.boundary ||
            p->stable_end <= p->epoch.boundary ||
            (member_role(&p->current, v->options.replica) == VSR_MEMBER_FULL &&
             v->status.role != VSR_MEMBER_FULL)) {
            if (!e->transferring && e->peer != 0 &&
                vsr_transition_epoch(v, e->peer, p->epoch.boundary)) {
                e->transferring = true;
                e->stage = EPOCH_CATCHUP;
                return true;
            }
        } else if (stable_configuration(v)) {
            e->stage = EPOCH_CATCHUP;
            return true;
        }
    }
    if (e->stage == EPOCH_CATCHUP && locally_installed(v)) {
        if (persist_phase(v, false))
            return true;
    }
    if (e->stage == EPOCH_INSTALL_WAIT && p->safe_sequence >= e->sequence) {
        p->epoch.phase = VSR_EPOCH_INSTALLED;
        vsr_transition_epoch_history_safe(v);
        e->issued = false;
        e->installed = true;
        e->stage = EPOCH_INSTALLED;
        e->promise = p->self != VSR_INDEX_NONE;
        e->announce = true;
        e->cursor = 0;
        if (p->self != VSR_INDEX_NONE) {
            e->started[p->self] = 1;
            p->replay = false;
            vsr_protocol_normal(v);
        }
        vsr_changed(v);
        return true;
    }
    /* STEADY settles the role, so an adoption that ends in the old one goes
     * first. */
    if (e->stage == EPOCH_INSTALLED && (quorum_ready(v) || e->successor) &&
        stable_configuration(v) && !vsr_checkpoint_adopting(v)) {
        if (persist_phase(v, true))
            return true;
    }
    if (e->stage == EPOCH_STEADY_WAIT && p->safe_sequence >= e->sequence) {
        p->epoch.phase = VSR_EPOCH_STEADY;
        e->issued = false;
        uint32_t role = member_role(&p->current, v->options.replica);
        if (role == VSR_MEMBER_NONE)
            v->status.state =
                learner(v) ? VSR_STATE_WARMING : VSR_STATE_RETIRED;
        else {
            v->status.role = role;
            if (role == VSR_MEMBER_WITNESS)
                v->status.applied = 0;
        }
        p->replay = false;
        settle(v);
        return true;
    }
    return send_announcements(v);
}

void vsr_epochs_complete(struct vsr *v, struct vsr_operation *operation,
                         const struct vsr_event *event, uint32_t lease)
{
    (void)lease;
    struct vsr_epochs *e = epochs(v);
    if ((uint32_t)operation->tag == EPOCH_SEND) {
        if (e->sends != 0)
            e->sends--;
        if (event->status != VSR_IO_OK && e->stage != EPOCH_IDLE) {
            e->announce = true;
            e->promise =
                e->installed && vsr_protocol(v)->self != VSR_INDEX_NONE;
            e->cursor = 0;
        }
    }
}

void vsr_epochs_old_send_complete(struct vsr *v, uint64_t epoch, uint64_t peer)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    struct vsr_epochs *e = epochs(v);
    if (e->final_wait == 0 || p->epoch.previous == NULL ||
        epoch != p->previous.epoch)
        return;
    const uint32_t i = vsr_member_index(&p->previous, peer);
    if (i != VSR_INDEX_NONE)
        e->final_busy &= ~(UINT32_C(1) << i);
}

uint64_t vsr_epochs_deadline(const struct vsr *v)
{
    const struct vsr_epochs *e = epochs_const(v);
    if (e->final_wait != 0 && e->final_at < e->retry_at &&
        (e->final_wait & ~e->final_busy) == 0 && stable_configuration(v))
        return e->final_at;
    return e->stage == EPOCH_IDLE || e->stage == EPOCH_LEAVE ? VSR_NO_DEADLINE
                                                             : e->retry_at;
}

void vsr_epochs_stop(struct vsr *v)
{
    struct vsr_epochs *e = epochs(v);
    e->stage = EPOCH_IDLE;
    e->retry_at = VSR_NO_DEADLINE;
    e->pending = NULL;
    e->learner = 0;
    e->final_wait = 0;
}
