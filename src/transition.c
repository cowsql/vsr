#include "config.h"

#include "transition.h"

#include "checked.h"
#include "checkpoint.h"
#include "epochs.h"
#include "extension.h"
#include "shapes.h"

#include <stdalign.h>
#include <string.h>

enum transition_tag {
    TAG_CONTROL = VSR_TAG_TRANSITION_FIRST,
    TAG_SERVE_LOAD,
    TAG_TARGET_LOAD,
    TAG_COMPARE_LOAD,
    TAG_ANCHOR_LOAD,
    TAG_OFFER_SEND
};

enum round_kind {
    ROUND_NONE,
    ROUND_VIEW,
    ROUND_RECOVERY,
    ROUND_CATCHUP,
    ROUND_WARM,
    ROUND_SETTLE,
    ROUND_EPOCH
};
enum target_goal {
    TARGET_PRIMARY,
    TARGET_BACKUP,
    TARGET_RECOVERY,
    TARGET_CATCHUP,
    TARGET_WARM,
    TARGET_EPOCH
};
enum target_phase {
    TARGET_DRAIN,
    TARGET_SNAPSHOT,
    TARGET_PREFIX,
    TARGET_FETCH,
    TARGET_COMPARE,
    TARGET_APPEND,
    TARGET_REPLAY,
    TARGET_NORMAL
};
enum server_phase { SERVER_FREE, SERVER_LOAD, SERVER_LOADING, SERVER_REPLY };
/* Whether this replica retains the entry a selected checkpoint closes with. */
enum anchor_state { ANCHOR_UNKNOWN, ANCHOR_RETAINED, ANCHOR_MISSING };

struct round_peer {
    struct vsr_nonce reply_nonce;
    struct vsr_nonce call; /* Of the last START_VIEW_CHANGE, when svc. */
    uint64_t stored;       /* Number of the last response, when recovered. */
    bool svc;
    bool dvc;
    bool recovered;
    bool svc_sent;
    bool recovery_sent;
    bool start_sent;
    bool reply_pending;
};

struct retained_offer {
    struct vsr_log_state state;
    struct vsr_shape_epoch epoch;
    struct vsr_shape_checkpoint checkpoint; /* used when state.checkpoint */
    uint64_t expires;
    uint32_t lease;
    uint32_t references;
    bool used;
    bool snapshot_pin;
};

struct state_server {
    struct vsr_fetch request;
    const struct vsr_loaded *loaded;
    uint64_t peer;
    uint64_t load_id;
    uint64_t retry_at;
    uint32_t offer;
    uint32_t lease;
    uint32_t phase;
    uint32_t response;
};

struct selected_target {
    struct vsr_log_state state;
    struct vsr_fetch request;
    const struct vsr_entry *entries;
    uint64_t source;
    uint64_t next;
    uint64_t sequence;
    uint64_t load_id;
    uint64_t compare_id;
    uint64_t anchor_id;
    /* Bounds on the last matching entry above the base. The first probe
     * tests the end of the overlap; after a mismatch, bisect the prefix. */
    uint64_t prefix_lo;
    uint64_t prefix_hi;
    uint64_t probe_op;
    uint64_t probe_view;
    uint64_t probe_epoch;
    uint64_t retry_at;
    uint64_t room_at; /* Until then a transfer without room waits for some. */
    uint32_t lease;
    uint32_t offer;
    uint32_t entries_lease;
    uint32_t entry_count;
    uint32_t append_offset;
    uint32_t goal;
    uint32_t phase;
    uint32_t anchor;
    uint32_t unanswered; /* Consecutive chunk fetches without a reply. */
    bool active;
    bool waiting;
    bool snapshot_started;
    bool snapshot_adopted;
    bool rebuild;
    bool foreign;
    bool prefix_at_end;
    bool prefix_probe_ready;
    bool settles; /* A warm-up from what a ROUND_SETTLE selected. */
};

/* Unanswered chunk fetches after which a transfer that may choose its donor
 * gives the source up: a removed donor retires once the new group is ready,
 * and a crashed one may never return, while other full members can serve the
 * same committed history. */
enum { TARGET_PATIENCE = 3 };

struct vsr_transition {
    struct round_peer peers[VSR_MAX_MEMBERS];
    struct retained_offer *offers;
    struct state_server *servers;
    struct selected_target target;
    struct vsr_log_state best;
    struct vsr_nonce recovery_nonce;
    struct vsr_nonce discovery_nonce;
    struct vsr_nonce learner_nonce; /* Of the RECOVERY of learner_peer. */
    /* What this replica's START_VIEW_CHANGE carries: drawn on entering the
     * view and, at its primary, again for each voting round. */
    struct vsr_nonce view_nonce;
    uint64_t best_source;
    uint64_t committed_floor;
    /* The highest view of this epoch that a RECOVERY_RESPONSE told this run of,
     * zero before any did. It outlives the round. */
    uint64_t highest_view;
    uint64_t retry_at;
    uint64_t election_at;
    uint64_t discovery_peer;
    uint64_t redirect_peer;
    uint64_t learner_peer; /* A learner owed a recovery response, or 0. */
    /* An idle learner's next round, or the end of its ROUND_SETTLE's turn. */
    uint64_t warm_at;
    /* The next question to a member of the seed. Unset, it is due. */
    uint64_t seed_at;
    uint32_t warm_cursor;
    uint32_t epoch_cursor;
    uint32_t seed_cursor;
    uint32_t best_lease;
    uint32_t best_offer;
    uint32_t local_offer;
    uint32_t round;
    uint32_t restore_state;
    uint64_t epoch_fence_sequence;
    uint64_t epoch_boundary;
    uint64_t installed_survived;
    uint32_t installed_origin;
    bool installed_foreign;
    bool best_present;
    /* At the primary of a view round: view_nonce was drawn after every
     * START_VIEW_CHANGE in peers arrived, q of them, so votes count. */
    bool voting;
    bool dvc_sent;
    bool discovery_waiting;
    /* The round follows one that selected nothing it could install: it asks
     * nobody until retry_at. */
    bool pausing;
    bool start_pending;
    bool ack_pending;
    bool boot_restore;
    bool boot_snapshot_started;
    bool enabled;
    bool uninitialized_hint;
    /* This replica may have voted in a group and forgotten it, so its local
     * state doesn't qualify it to vote: it started with RECOVER and had no
     * store, or one kept under replicated durability, whether or not its
     * configuration names it, or it restored a member's RECOVERING record.
     * Every hard state records it (recovery_owed), and a durable store that
     * says so sets it again. A completed quorum recovery clears it, or a
     * learner's proof that it never voted in a later epoch (ROUND_SETTLE); until
     * then each learned epoch that names the replica and has f > 0 starts that
     * recovery instead of installing one donor's history. */
    uint32_t recovery_owed; /* enum vsr_recovery_owed */
    bool redirect_pending;
    bool warmed;
    /* An earlier round of the recovery, warm-up or epoch transfer under way has
     * installed its checkpoint, and the application runs on from there. */
    bool rebuilt;
};

struct transition_plan {
    size_t size, alignment, offers, servers;
};

static struct vsr_transition *transition(struct vsr *v)
{
    return ((struct vsr_extension *)vsr_protocol(v)->extension)->transition;
}

static const struct vsr_transition *transition_const(const struct vsr *v)
{
    return ((const struct vsr_extension *)vsr_protocol_const(v)->extension)
        ->transition;
}

static bool slice(struct transition_plan *plan, size_t count, size_t size,
                  size_t *offset)
{
    size_t padding =
        (plan->alignment - plan->size % plan->alignment) % plan->alignment;
    size_t bytes;
    return vsr_size_add(plan->size, padding, offset) &&
           vsr_size_mul(count, size, &bytes) &&
           vsr_size_add(*offset, bytes, &plan->size);
}

static bool transition_plan(const struct vsr_options *options,
                            struct transition_plan *plan)
{
    memset(plan, 0, sizeof(*plan));
    plan->size = sizeof(struct vsr_transition);
    plan->alignment =
        options->cache_line_bytes == 0 ? 64 : options->cache_line_bytes;
    if (plan->alignment < alignof(max_align_t))
        plan->alignment = alignof(max_align_t);
    return slice(plan, options->limits.transfers, sizeof(struct retained_offer),
                 &plan->offers) &&
           slice(plan, options->limits.transfers, sizeof(struct state_server),
                 &plan->servers);
}

int vsr_transition_size(const struct vsr_options *options, size_t *size,
                        size_t *alignment)
{
    struct transition_plan plan;
    if (!transition_plan(options, &plan))
        return VSR_ELIMIT;
    *size = plan.size;
    *alignment = plan.alignment;
    return VSR_OK;
}

void vsr_transition_init(struct vsr *v, void *memory, size_t size)
{
    (void)size;
    struct transition_plan plan;
    if (!transition_plan(&v->options, &plan))
        return;
    struct vsr_transition *t = memory;
    unsigned char *base = memory;
    t->offers = (void *)(base + plan.offers);
    t->servers = (void *)(base + plan.servers);
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        t->offers[i].lease = VSR_INDEX_NONE;
        t->servers[i].lease = t->servers[i].offer = VSR_INDEX_NONE;
        t->servers[i].retry_at = VSR_NO_DEADLINE;
    }
    t->best_lease = t->best_offer = t->local_offer = VSR_INDEX_NONE;
    t->target.lease = t->target.offer = t->target.entries_lease =
        VSR_INDEX_NONE;
    t->retry_at = t->election_at = t->warm_at = t->seed_at = VSR_NO_DEADLINE;
}

static bool expired(const struct vsr *v, uint64_t at)
{
    return v->time_set && at != VSR_NO_DEADLINE && v->now >= at;
}

/* A replica in neither group of its current configuration: a JOIN learner,
 * warming without a vote, or one restarted during warm-up. */
static bool learner(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->self == VSR_INDEX_NONE &&
           (p->epoch.previous == NULL ||
            vsr_member_index(p->epoch.previous, v->options.replica) ==
                VSR_INDEX_NONE);
}

static bool hard_safe(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->hard_sequence != 0 && !p->hard_dirty &&
           p->safe_sequence >= p->hard_sequence;
}

/* The last committed position a full replica may apply. Application beyond the
 * boundary belongs to the new epoch's full members: a removed or demoted member
 * stops there (the epoch module refuses later entries), and a donor from the
 * new group may offer a committed position past it. */
static uint64_t applied_limit(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    uint32_t role = p->self == VSR_INDEX_NONE
                        ? VSR_MEMBER_NONE
                        : p->current.members[p->self].role;
    uint32_t previous = VSR_MEMBER_NONE;
    if (p->epoch.previous != NULL) {
        uint32_t index =
            vsr_member_index(p->epoch.previous, v->options.replica);
        if (index != VSR_INDEX_NONE)
            previous = p->epoch.previous->members[index].role;
    }
    if (role != VSR_MEMBER_FULL &&
        (role == VSR_MEMBER_WITNESS || previous == VSR_MEMBER_FULL) &&
        p->epoch.boundary < p->stable_commit)
        return p->epoch.boundary;
    return p->stable_commit;
}

static bool applied_through(const struct vsr *v, uint64_t op)
{
    return v->status.applied >= op &&
           vsr_protocol_const(v)->clients_stored >= op;
}

/* A full replica has replayed what a transfer or a restart needs to end, and the
 * store holds the results: all that it may apply, but inside a handoff no more
 * than the boundary. A CHECK_EPOCH past that can't be applied before the epoch is
 * STEADY here, which needs the transfer or the restart to have ended. One that
 * ends there has been notified of the rest, so that it has met a committed
 * boundary which ends this epoch too. */
static bool replayed(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    if (v->status.role != VSR_MEMBER_FULL ||
        applied_through(v, applied_limit(v)))
        return true;
    return p->epoch.phase != VSR_EPOCH_STEADY &&
           applied_through(v, p->epoch.boundary) &&
           p->notified_commit >= applied_limit(v);
}

/* Whether a full replica still applies committed entries. Short of
 * applied_limit only a CHECK_EPOCH stops it, until its epoch is STEADY here. */
static bool replays(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct vsr_log_slot *slot;
    if (v->status.role != VSR_MEMBER_FULL ||
        applied_through(v, applied_limit(v)))
        return false;
    slot = vsr_protocol_log_find(v, v->status.applied + 1);
    return p->application_busy || p->results_pending || slot == NULL ||
           vsr_epochs_apply_allowed(v, &slot->entry);
}

/* Whether a CHECK_EPOCH stops a full replica's application for now. */
static bool held(const struct vsr *v)
{
    return v->status.role == VSR_MEMBER_FULL &&
           !applied_through(v, applied_limit(v)) && !replays(v);
}

/* Ends the replay of a transfer or a restart. What is committed by now and not
 * applied yet, which only a handoff leaves, is applied as a replay all the same:
 * the replica may have applied it before. */
static void end_replay(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    p->replay = false;
    p->replay_through = p->stable_commit;
}

static bool full_member(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return p->self != VSR_INDEX_NONE &&
           p->current.members[p->self].role == VSR_MEMBER_FULL;
}

static bool send_tagged(struct vsr *v, uint64_t peer, uint32_t type,
                        uint64_t number, const void *body,
                        const uint32_t *leases, uint32_t count, uint64_t tag)
{
    struct vsr_message message = {v->options.cluster,
                                  v->status.epoch,
                                  v->status.view,
                                  v->options.replica,
                                  type,
                                  0,
                                  number,
                                  body};
    return vsr_protocol_emit(v, VSR_OP_SEND, peer, tag, &message, leases, count,
                             0);
}

static bool send_control(struct vsr *v, uint64_t peer, uint32_t type,
                         uint64_t number, const void *body,
                         const uint32_t *leases, uint32_t count)
{
    return send_tagged(v, peer, type, number, body, leases, count, TAG_CONTROL);
}

/* The copy's pointers aim into the copy, never at the source. */
static void copy_checkpoint(struct vsr_shape_checkpoint *target,
                            const struct vsr_checkpoint *source)
{
    target->checkpoint = *source;
    vsr_epoch_copy(&target->epoch, source->epoch);
    target->checkpoint.epoch = &target->epoch.epoch;
    if (source->manifest.count != 0) {
        memcpy(target->manifest, source->manifest.spans,
               vsr_shape_spans_size(source->manifest.count));
        target->checkpoint.manifest.spans = target->manifest;
    }
}

static void release_offer(struct vsr *v, uint32_t index)
{
    struct retained_offer *offer = &transition(v)->offers[index];
    if (!offer->used)
        return;
    if (offer->snapshot_pin)
        vsr_checkpoint_unpin(v, offer->checkpoint.checkpoint.id);
    vsr_lease_release(v, offer->lease);
    offer->lease = VSR_INDEX_NONE;
    offer->used = false;
    offer->snapshot_pin = false;
}

static void offer_reference(struct vsr *v, uint32_t index)
{
    if (index != VSR_INDEX_NONE)
        transition(v)->offers[index].references++;
}

static void offer_unreference(struct vsr *v, uint32_t index)
{
    if (index == VSR_INDEX_NONE)
        return;
    struct retained_offer *offer = &transition(v)->offers[index];
    if (offer->references == 0) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return;
    }
    offer->references--;
}

/* The output graph owns copied metadata, while the indexed revision and
 * snapshot image retain their separate pin until SEND completion. */
static bool send_offer(struct vsr *v, uint64_t peer, uint32_t type,
                       uint64_t number, const void *body,
                       const uint32_t *leases, uint32_t count, uint32_t index)
{
    uint64_t tag = index == VSR_INDEX_NONE
                       ? TAG_CONTROL
                       : TAG_OFFER_SEND | ((uint64_t)index << 32);
    if (!send_tagged(v, peer, type, number, body, leases, count, tag))
        return false;
    offer_reference(v, index);
    return true;
}

static bool foreign_view(const struct vsr *v, uint64_t view);

static uint32_t offer_current(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (foreign_view(v, v->status.view) ||
        p->epoch.boundary > p->stable_commit || !hard_safe(v) ||
        !vsr_checkpoint_revision_ready(v) || p->stable_end != p->written_end ||
        p->written_end != p->log_end)
        return VSR_INDEX_NONE;
    uint32_t free_index = VSR_INDEX_NONE;
    uint32_t victim = VSR_INDEX_NONE;
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        struct retained_offer *offer = &t->offers[i];
        if (offer->used && offer->state.revision.sequence == p->safe_sequence &&
            !expired(v, offer->expires)) {
            offer->expires = vsr_after(v, v->options.transfer_timeout_ns);
            return i;
        }
        if (!offer->used ||
            (offer->references == 0 && expired(v, offer->expires)))
            free_index = i;
        if (offer->used && offer->references == 0 &&
            (victim == VSR_INDEX_NONE ||
             offer->expires < t->offers[victim].expires))
            victim = i;
    }
    /* Idle historical advertisements cannot prevent a current fenced vote or
     * START_VIEW when transfers=1. Eviction makes future requests explicitly
     * revalidate via STATE_UNAVAILABLE; in-flight indexed reads stay pinned. */
    if (free_index == VSR_INDEX_NONE)
        free_index = victim;
    if (free_index == VSR_INDEX_NONE)
        return free_index;
    struct retained_offer *offer = &t->offers[free_index];
    release_offer(v, free_index);
    vsr_epoch_copy(&offer->epoch, &p->epoch);
    offer->state = (struct vsr_log_state){
        .revision = {v->options.incarnation, p->safe_sequence},
        .view = v->status.view,
        .last_normal_view = p->last_normal_view,
        .committed = p->stable_commit,
        .log_begin = p->log_begin,
        .log_end = p->stable_end,
        .survived = p->survived,
        .origin = p->origin,
        .partial = p->partial,
        .epoch = &offer->epoch.epoch,
    };
    uint32_t lease = VSR_INDEX_NONE;
    const struct vsr_checkpoint *checkpoint =
        vsr_checkpoint_published(v, &lease);
    if (checkpoint != NULL) {
        copy_checkpoint(&offer->checkpoint, checkpoint);
        /* A failed retain has failed the engine; leave the slot unused. */
        if (!vsr_lease_retain(v, lease))
            return VSR_INDEX_NONE;
        offer->lease = lease;
        if (v->status.role == VSR_MEMBER_FULL) {
            if (!vsr_checkpoint_pin(v, checkpoint->id)) {
                vsr_lease_release(v, lease);
                offer->lease = VSR_INDEX_NONE;
                return VSR_INDEX_NONE;
            }
            offer->snapshot_pin = true;
        }
        offer->state.checkpoint = &offer->checkpoint.checkpoint;
    }
    if (p->log_begin > 1 && checkpoint == NULL) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return VSR_INDEX_NONE;
    }
    offer->references = 0;
    offer->expires = vsr_after(v, v->options.transfer_timeout_ns);
    offer->used = true;
    return free_index;
}

static uint32_t offer_find(struct vsr *v, struct vsr_revision revision)
{
    if (!vsr_id_equal(revision.incarnation, v->options.incarnation))
        return VSR_INDEX_NONE;
    struct vsr_transition *t = transition(v);
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        if (t->offers[i].used &&
            t->offers[i].state.revision.sequence == revision.sequence &&
            !expired(v, t->offers[i].expires))
            return i;
    }
    return VSR_INDEX_NONE;
}

static void clear_best(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    vsr_lease_release(v, t->best_lease);
    offer_unreference(v, t->best_offer);
    t->best_lease = t->best_offer = VSR_INDEX_NONE;
    t->best_present = false;
}

static void clear_target(struct vsr *v)
{
    struct selected_target *target = &transition(v)->target;
    vsr_lease_release(v, target->entries_lease);
    vsr_lease_release(v, target->lease);
    offer_unreference(v, target->offer);
    memset(target, 0, sizeof(*target));
    target->entries_lease = target->lease = target->offer = VSR_INDEX_NONE;
}

/* A later number has no committed floor from our working history, even
 * while we retain its data for comparison. */
static bool foreign_view(const struct vsr *v, uint64_t view)
{
    return VSR_VIEW_RESTART(view) >
           VSR_VIEW_RESTART(vsr_protocol_const(v)->last_normal_view);
}

/* The committed floor takes in what this replica itself knows committed. */
static void raise_floor(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (foreign_view(v, v->status.view))
        return;
    if (t->committed_floor < vsr_protocol(v)->desired_commit)
        t->committed_floor = vsr_protocol(v)->desired_commit;
    if (t->committed_floor < v->status.committed)
        t->committed_floor = v->status.committed;
}

static void reset_round(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (t->target.active && t->target.snapshot_adopted)
        vsr_checkpoint_cancel_adoption(v);
    clear_best(v);
    clear_target(v);
    offer_unreference(v, t->local_offer);
    t->local_offer = VSR_INDEX_NONE;
    memset(t->peers, 0, sizeof(t->peers));
    t->voting = false;
    t->dvc_sent = false;
    t->learner_peer = 0;
    t->discovery_waiting = false;
    t->pausing = false;
    t->start_pending = false;
    t->ack_pending = false;
    t->warm_at = VSR_NO_DEADLINE;
    raise_floor(v);
}

static void enter_view(struct vsr *v, uint64_t view)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (view == UINT64_MAX || view < v->status.view ||
        p->self == VSR_INDEX_NONE)
        return;
    reset_round(v);
    if (!vsr_protocol_nonce(v, &t->view_nonce))
        return;
    t->enabled = true;
    t->round = ROUND_VIEW;
    v->status.view = view;
    v->status.primary = vsr_primary(&p->current, view);
    v->status.state = VSR_STATE_VIEW_CHANGE;
    p->hard_dirty = true;
    t->retry_at = v->time_set ? v->now : VSR_NO_DEADLINE;
    /* Armed by view_poll once a quorum has called for the view. */
    t->election_at = VSR_NO_DEADLINE;
    vsr_changed(v);
}

static bool next_view(struct vsr *v)
{
    const uint64_t view = v->status.view;
    if (view >= UINT64_MAX - 1 ||
        VSR_VIEW_RESTART(view + 1) != VSR_VIEW_RESTART(view)) {
        vsr_fail(v, VSR_FAILURE_EXHAUSTED, NULL, VSR_IO_OK);
        return false;
    }
    enter_view(v, view + 1);
    return true;
}

/* A catch-up and a backup's transfer after START_VIEW follow a primary that
 * may be healthy: the view ends only once they have stopped. The caller has
 * seen progress. Any other round or transfer keeps the timer it has. */
static void renew_election(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (t->round == ROUND_CATCHUP ||
        (t->target.active && t->target.goal == TARGET_BACKUP))
        t->election_at = vsr_after(v, v->options.view_timeout_ns);
}

static bool compatible_offer(const struct vsr *v,
                             const struct vsr_log_state *state)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return vsr_membership_equal(&p->current, state->epoch->current) &&
           state->epoch->boundary == p->epoch.boundary &&
           ((state->epoch->previous == NULL && p->epoch.previous == NULL) ||
            (state->epoch->previous != NULL && p->epoch.previous != NULL &&
             vsr_membership_equal(state->epoch->previous, p->epoch.previous)));
}

/* Whether a replica can rebuild the application from an offer and then go on with
 * the entries of its log. A witness that the group makes a full member needs a
 * checkpoint that reaches its log, or the entries in between would be missing.
 * Without one it would begin at genesis, so it may have no anchor of its own
 * either: that one lets go of the log up to it. The witness passes over any other
 * offer and asks again, and a full member that is asked takes a checkpoint that
 * reaches (decisions/promoted-witness-waits-for-checkpoint). A TRIM or an anchor
 * from before the epoch can still be under way, and no new one starts before the
 * handoff ends, so the offer counts once there is none. */
static bool offer_reaches(const struct vsr *v,
                          const struct vsr_log_state *state)
{
    if (foreign_view(v, state->last_normal_view) ||
        v->status.role != VSR_MEMBER_WITNESS || !full_member(v))
        return true;
    if (!vsr_checkpoint_settled(v))
        return false;
    return state->checkpoint == NULL
               ? vsr_checkpoint_published(v, NULL) == NULL
               : state->checkpoint->op + 1 >= vsr_protocol_const(v)->log_begin;
}

static bool same_checkpoint(const struct vsr_checkpoint *left,
                            const struct vsr_checkpoint *right)
{
    if (left == NULL || right == NULL)
        return left == right;
    return vsr_id_equal(left->id, right->id) && left->op == right->op &&
           left->view == right->view &&
           vsr_epoch_equal(left->epoch, right->epoch) &&
           vsr_blob_equal(&left->manifest, &right->manifest);
}

static bool same_offer(const struct vsr_log_state *left,
                       const struct vsr_log_state *right)
{
    return vsr_revision_equal(left->revision, right->revision) &&
           left->view == right->view &&
           left->last_normal_view == right->last_normal_view &&
           left->committed == right->committed &&
           left->log_begin == right->log_begin &&
           left->log_end == right->log_end &&
           left->survived == right->survived && left->origin == right->origin &&
           left->partial == right->partial &&
           vsr_epoch_equal(left->epoch, right->epoch) &&
           same_checkpoint(left->checkpoint, right->checkpoint);
}

static void consider_offer(struct vsr *v, uint64_t source,
                           const struct vsr_log_state *state, uint32_t lease,
                           uint32_t local_offer)
{
    struct vsr_transition *t = transition(v);
    if (state->committed > t->committed_floor)
        t->committed_floor = state->committed;
    bool better =
        !t->best_present ||
        state->last_normal_view > t->best.last_normal_view ||
        (state->last_normal_view == t->best.last_normal_view &&
         state->log_end > t->best.log_end) ||
        (state->last_normal_view == t->best.last_normal_view &&
         state->log_end == t->best.log_end && source < t->best_source);
    if (!better)
        return;
    /* A failed retain has failed the engine; the previous best stays. */
    if (!vsr_lease_retain(v, lease))
        return;
    offer_reference(v, local_offer);
    clear_best(v);
    t->best = *state;
    t->best.entries = (struct vsr_entries){0};
    t->best_source = source;
    t->best_lease = lease;
    t->best_offer = local_offer;
    t->best_present = true;
}

static void select_best(struct vsr *v, uint32_t goal, bool rebuild)
{
    struct vsr_transition *t = transition(v);
    if (!t->best_present || t->best.log_end <= t->committed_floor) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return;
    }
    clear_target(v);
    struct selected_target *target = &t->target;
    target->state = t->best;
    target->source = t->best_source;
    target->lease = t->best_lease;
    target->offer = t->best_offer;
    target->goal = goal;
    target->phase = TARGET_DRAIN;
    target->active = true;
    target->foreign = foreign_view(v, target->state.last_normal_view);
    target->rebuild = rebuild || target->foreign;
    target->room_at = VSR_NO_DEADLINE;
    t->best_lease = t->best_offer = VSR_INDEX_NONE;
    t->best_present = false;
    target->retry_at = v->time_set ? v->now : VSR_NO_DEADLINE;
}

static void begin_recovery(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    reset_round(v);
    if (!vsr_protocol_nonce(v, &t->recovery_nonce))
        return;
    t->enabled = true;
    t->round = ROUND_RECOVERY;
    if (t->recovery_owed == VSR_OWED_NONE)
        t->recovery_owed = VSR_OWED_RESTART;
    v->status.state = VSR_STATE_RECOVERING;
    p->hard_dirty = true;
    t->retry_at = v->time_set ? v->now : VSR_NO_DEADLINE;
    t->election_at = VSR_NO_DEADLINE;
    vsr_changed(v);
}

/* A learner that owes a quorum recovery asks the epoch it follows whether that
 * epoch had ended before this run (decisions/learner-settles-its-debt). It stays
 * WARMING and stores nothing. The round has one heartbeat, and then warm_poll
 * goes on with the warm-up from a single member, which needs no quorum. */
static void begin_settling(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    reset_round(v);
    if (!vsr_protocol_nonce(v, &t->recovery_nonce))
        return;
    t->round = ROUND_SETTLE;
    t->retry_at = v->now;
    t->warm_at = vsr_after(v, v->options.heartbeat_ns);
}

/* A learner is not bound to one donor: any NORMAL full member can answer
 * its discovery. Rotate through the membership it knows so a crashed peer
 * cannot stall warm-up indefinitely. */
static uint64_t warm_peer(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    for (uint32_t i = 0; i < p->current.count; i++) {
        uint32_t index = (t->warm_cursor + i) % p->current.count;
        const struct vsr_member *member = &p->current.members[index];
        if (member->role == VSR_MEMBER_FULL &&
            member->id != v->options.replica) {
            t->warm_cursor = index + 1;
            return member->id;
        }
    }
    return v->status.primary;
}

/* An epoch installation takes any full member of either group that holds the
 * boundary as its donor, changing view or not
 * (decisions/handoff-takes-any-donors-history), so it is not bound to the one
 * that announced the epoch: a donor that retired, crashed, or still lacks the
 * boundary never answers, and the next retry moves on to another member. */
static uint64_t epoch_peer(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    uint32_t previous = p->epoch.previous == NULL ? 0 : p->previous.count;
    uint32_t total = p->current.count + previous;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t index = (t->epoch_cursor + i) % total;
        const struct vsr_member *member =
            index < p->current.count
                ? &p->current.members[index]
                : &p->previous.members[index - p->current.count];
        if (member->role == VSR_MEMBER_FULL &&
            member->id != v->options.replica) {
            t->epoch_cursor = index + 1;
            return member->id;
        }
    }
    return t->discovery_peer;
}

static void begin_discovery(struct vsr *v, uint64_t peer, bool warming)
{
    struct vsr_transition *t = transition(v);
    uint32_t state = warming ? VSR_STATE_WARMING : VSR_STATE_VIEW_CHANGE;
    reset_round(v);
    t->enabled = true;
    t->round = warming ? ROUND_WARM : ROUND_CATCHUP;
    t->discovery_peer = peer;
    t->retry_at = v->time_set ? v->now : VSR_NO_DEADLINE;
    /* Only a catch-up elects: a learner has no vote. */
    t->election_at =
        warming ? VSR_NO_DEADLINE : vsr_after(v, v->options.view_timeout_ns);
    /* Missing messages do not invalidate an intact voting history. Persist a
     * view-change fence so a later durable restart retains that eligibility;
     * only state-loss recovery requires a quorum of other normal replicas.
     * A learner has no vote to fence: its warm-up record was persisted when
     * its store was created, and repeated discovery must not rewrite it. */
    bool changed = !warming || v->status.state != state;
    if (!warming)
        vsr_protocol(v)->hard_dirty = true;
    v->status.state = state;
    if (changed)
        vsr_changed(v);
}

/* Makes the round just begun ask nobody before retry_ns has passed. */
static void pause_round(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    t->pausing = true;
    t->retry_at = vsr_after(v, v->options.retry_ns);
}

/* Whether the round still waits. The first time it doesn't ends the wait, and
 * retry_at is then the timer of a round that has asked nobody. */
static bool round_pauses(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (t->pausing && expired(v, t->retry_at))
        t->pausing = false;
    return t->pausing;
}

/* The transfer is over, and the epoch module or the warm-up goes on from here. */
static void end_transfer(struct vsr *v, uint32_t state)
{
    struct vsr_transition *t = transition(v);
    end_replay(v);
    clear_target(v);
    t->round = ROUND_NONE;
    t->rebuilt = false;
    t->warmed = true;
    v->status.state = state;
}

/* Whether an epoch transfer that gives its donor up leaves what the epoch module
 * installs without one: the history through the boundary, committed and stored,
 * in the role the epoch gives this replica. From the fetch phase on, the
 * checkpoint is installed, and no chunk is in the store while a request is out
 * or the transfer lacks room. A member that owes a quorum recovery may have
 * voted in the epoch, so a part of a donor's log is not enough for it. */
static bool installs_own_history(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct vsr_transition *t = transition_const(v);
    return t->target.phase == TARGET_FETCH &&
           p->stable_commit >= p->epoch.boundary &&
           p->stable_end > p->epoch.boundary &&
           (!full_member(v) || v->status.role == VSR_MEMBER_FULL) &&
           (t->recovery_owed == VSR_OWED_NONE || p->self == VSR_INDEX_NONE);
}

/* The selected history couldn't be installed. Whatever refused it, a peer, the
 * host's FETCH, is likely to refuse again at once, so the next round waits. The
 * next view is another member's turn and doesn't. */
static void restart_selection(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    uint32_t goal = t->target.goal;
    if (goal == TARGET_PRIMARY) {
        (void)next_view(v);
        return;
    }
    if (goal == TARGET_EPOCH && !t->target.foreign && installs_own_history(v)) {
        end_transfer(v, VSR_STATE_TRANSITIONING);
        return;
    }
    if (goal == TARGET_EPOCH) {
        uint64_t boundary = t->epoch_boundary;
        (void)vsr_transition_epoch(v, epoch_peer(v), boundary);
    } else if (goal == TARGET_RECOVERY) {
        begin_recovery(v);
    } else {
        begin_discovery(v, v->status.primary, goal == TARGET_WARM);
    }
    pause_round(v);
}

static int receive_fetch(struct vsr *v, const struct vsr_message *message)
{
    struct vsr_transition *t = transition(v);
    const struct vsr_fetch *request = message->body;
    uint32_t slot = VSR_INDEX_NONE;
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        if (t->servers[i].phase != SERVER_FREE &&
            t->servers[i].peer == message->from &&
            vsr_nonce_equal(t->servers[i].request.nonce, request->nonce))
            return VSR_OK;
        if (t->servers[i].phase == SERVER_FREE)
            slot = i;
    }
    /* A fetch this replica can't serve now is dropped: the fetching replica
     * asks again after retry_ns (decisions/messages-dropped-not-refused). */
    if (slot == VSR_INDEX_NONE)
        return VSR_OK;
    bool discovery = request->revision.sequence == 0;
    if (discovery &&
        VSR_VIEW_RESTART(message->view) == VSR_VIEW_RESTART(v->status.view))
        vsr_checkpoint_ask(v, message->from);
    /* A discovery offer endorses the sender's history as a NORMAL one in its
     * last normal view: an epoch transfer installs it and enters that view,
     * and a catch-up or a warm-up does when that is also the offered view. A
     * recovering replica's view and last normal view are pre-crash metadata it
     * has not validated with a quorum, so it does not offer them, just as it
     * answers no recovery request. A range fetch names a revision this
     * incarnation already published; that revision's metadata and contents are
     * fixed, so serving it endorses nothing new.
     * Liveness is unaffected: discovery targets a NORMAL primary (catch-up),
     * the NEW_EPOCH sender and then the full members of either group
     * (handoff), or the primary and then the current group's full members
     * (warm-up), and the requester retries on its timer. */
    if (discovery && v->status.state == VSR_STATE_RECOVERING)
        return VSR_OK;
    uint32_t offer =
        discovery ? offer_current(v) : offer_find(v, request->revision);
    bool unavailable = offer == VSR_INDEX_NONE;
    if (!unavailable && !discovery) {
        const struct vsr_log_state *state = &t->offers[offer].state;
        unavailable =
            request->first < state->log_begin ||
            request->end > state->log_end ||
            VSR_VIEW_RESTART(state->view) != VSR_VIEW_RESTART(v->status.view);
    }
    if (unavailable)
        offer = offer_current(v);
    if (offer == VSR_INDEX_NONE)
        return VSR_OK;
    t->enabled = true;
    struct state_server *server = &t->servers[slot];
    server->request = *request;
    server->peer = message->from;
    server->offer = offer;
    server->lease = VSR_INDEX_NONE;
    server->loaded = NULL;
    server->response = unavailable ? VSR_MSG_STATE_UNAVAILABLE
                       : message->type == VSR_MSG_GET_LOG ? VSR_MSG_LOG
                                                          : VSR_MSG_NEW_STATE;
    server->phase = unavailable || discovery || request->first == request->end
                        ? SERVER_REPLY
                        : SERVER_LOAD;
    server->retry_at = VSR_NO_DEADLINE;
    offer_reference(v, offer);
    t->offers[offer].expires = vsr_after(v, v->options.transfer_timeout_ns);
    return VSR_OK;
}

/* The payload budget of a waiting server slot's LOAD: the request's, less the
 * manifest its reply carries, within what is free now. Zero while less than
 * one command fits. */
static uint64_t server_load_bytes(const struct vsr *v,
                                  const struct state_server *server)
{
    const struct vsr_checkpoint *checkpoint =
        transition_const(v)->offers[server->offer].state.checkpoint;
    uint64_t bytes = server->request.max_bytes;
    uint64_t available = vsr_protocol_available_bytes(v);
    if (checkpoint != NULL)
        bytes -= checkpoint->manifest.size;
    if (available < bytes)
        bytes = available;
    return bytes < v->options.limits.command_bytes ? 0 : bytes;
}

static bool server_poll(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        struct state_server *server = &t->servers[i];
        if (server->phase == SERVER_FREE || server->phase == SERVER_LOADING)
            continue;
        struct retained_offer *offer = &t->offers[server->offer];
        if (server->phase == SERVER_LOAD) {
            if (server->retry_at != VSR_NO_DEADLINE &&
                !expired(v, server->retry_at))
                continue;
            uint64_t bytes = server_load_bytes(v, server);
            if (bytes == 0)
                continue;
            struct vsr_store_read read = {offer->state.revision.sequence,
                                          server->request.first,
                                          server->request.end,
                                          {0, 0},
                                          bytes,
                                          VSR_LOAD_LOG,
                                          server->request.max_entries};
            uint64_t tag = TAG_SERVE_LOAD | ((uint64_t)i << 32);
            if (!vsr_protocol_emit(v, VSR_OP_LOAD, 0, tag, &read, NULL, 0,
                                   bytes))
                continue;
            server->load_id = vsr_operation_last_id(v);
            server->phase = SERVER_LOADING;
            return true;
        }
        if (VSR_VIEW_RESTART(offer->state.view) !=
            VSR_VIEW_RESTART(v->status.view)) {
            vsr_lease_release(v, server->lease);
            offer_unreference(v, server->offer);
            server->lease = server->offer = VSR_INDEX_NONE;
            server->phase = SERVER_FREE;
            server->loaded = NULL;
            return true;
        }
        struct vsr_state_chunk chunk = {server->request.nonce, offer->state,
                                        server->request.first,
                                        server->request.first};
        chunk.state.entries = (struct vsr_entries){0};
        if (server->loaded != NULL) {
            chunk.state.entries = (struct vsr_entries){
                server->loaded->items, server->loaded->count, 0};
            chunk.next = server->loaded->next;
        } else if (server->response != VSR_MSG_STATE_UNAVAILABLE) {
            chunk.next = server->request.end;
        }
        uint32_t leases[2] = {offer->lease, server->lease};
        if (!send_offer(v, server->peer, server->response,
                        offer->state.log_end - 1, &chunk, leases, 2,
                        server->offer))
            continue;
        vsr_lease_release(v, server->lease);
        offer_unreference(v, server->offer);
        server->lease = server->offer = VSR_INDEX_NONE;
        server->phase = SERVER_FREE;
        server->loaded = NULL;
        return true;
    }
    return false;
}

/* How many entries a range fetch may ask for, and the byte limit that goes
 * with them: as many as batch_entries and the payload budget allow. A chunk
 * is an input this replica must admit with its standing progress reserve
 * intact, so the request is sized from the budget free now, never below the
 * one entry every fetch may reserve and never above message_bytes. A chunk
 * that no longer fits when it arrives is refused, and the retry timer
 * fetches it again, sized to the budget free then. */
static uint64_t fetch_budget(const struct vsr *v, uint32_t *entries)
{
    const struct vsr_limits *limits = &v->options.limits;
    uint64_t budget = vsr_protocol_available_bytes(v);
    budget = budget > v->progress_bytes ? budget - v->progress_bytes : 0;
    uint64_t least = limits->command_bytes + limits->manifest_bytes;
    if (budget < least)
        budget = least;
    if (budget > limits->message_bytes)
        budget = limits->message_bytes;
    uint64_t count = (budget - limits->manifest_bytes) / limits->command_bytes;
    if (count > limits->batch_entries)
        count = limits->batch_entries;
    *entries = (uint32_t)count;
    return limits->manifest_bytes + count * limits->command_bytes;
}

/* Load up to count entries of [first, end) from the named revision, fewer
 * when the payload budget or message_bytes holds less; at least one. */
static bool target_load(struct vsr *v, uint64_t sequence, uint64_t first,
                        uint64_t end, uint32_t count, uint32_t tag,
                        uint64_t *id)
{
    const struct vsr_limits *limits = &v->options.limits;
    uint64_t bytes = vsr_protocol_available_bytes(v);
    if (bytes < limits->command_bytes)
        return false;
    if (bytes > limits->message_bytes)
        bytes = limits->message_bytes;
    if (end - first < count)
        count = (uint32_t)(end - first);
    if (bytes / limits->command_bytes < count)
        count = (uint32_t)(bytes / limits->command_bytes);
    bytes = (uint64_t)count * limits->command_bytes;
    struct vsr_store_read read = {sequence, first,        end,  {0, 0},
                                  bytes,    VSR_LOAD_LOG, count};
    if (!vsr_protocol_emit(v, VSR_OP_LOAD, 0, tag, &read, NULL, 0, bytes))
        return false;
    *id = vsr_operation_last_id(v);
    return true;
}

/* A proposal is identified by its epoch, view, and op: one primary assigns
 * each op once per view, and a boundary entry belongs to the epoch it ends.
 * A replica that kept its state and holds that exact entry accepted it after
 * installing the proposing view's history, so its whole retained prefix is the
 * committed one and needs neither the anchor nor its image. One that kept its
 * state and holds anything else at that op was never part of the quorum that
 * committed it, and such an unverifiable prefix must be replaced. This says
 * nothing of a replica that lost its state, which may have been in that
 * quorum: recovery_poll holds back a witness that recovers. The checkpoint
 * names the epoch it was taken in, which can be older than this one. */
static uint64_t anchor_epoch(const struct vsr_checkpoint *checkpoint)
{
    if (checkpoint->op != 0 && checkpoint->op == checkpoint->epoch->boundary &&
        checkpoint->epoch->previous != NULL)
        return checkpoint->epoch->previous->epoch;
    return checkpoint->epoch->current->epoch;
}

static bool anchor_retained(const struct vsr_entry *entry,
                            const struct vsr_checkpoint *checkpoint)
{
    return entry->op == checkpoint->op && entry->view == checkpoint->view &&
           entry->epoch == anchor_epoch(checkpoint);
}

static void reject_discarded_routes(struct vsr *v, uint64_t first)
{
    struct vsr_protocol *p = vsr_protocol(v);
    vsr_protocol_log_clear(v, first);
    vsr_protocol_history_changed(v);
    for (uint32_t i = 0; i < v->options.limits.pending_requests; i++) {
        struct vsr_route *route = &p->routes[i];
        if (route->state == VSR_ROUTE_WAIT && route->op >= first) {
            route->state = VSR_ROUTE_REPLY;
            route->reply = VSR_REPLY_NOT_PRIMARY;
            route->executed = false;
        }
    }
}

static void take_chunk(struct vsr *v, const struct vsr_entry *entries,
                       uint32_t count, uint32_t lease)
{
    struct selected_target *target = &transition(v)->target;
    /* A failed retain has failed the engine; the chunk is not adopted. */
    if (!vsr_lease_retain(v, lease))
        return;
    vsr_lease_release(v, target->entries_lease);
    target->entries = entries;
    target->entry_count = count;
    target->entries_lease = lease;
    target->append_offset = 0;
    target->waiting = false;
    target->unanswered = 0;
    target->load_id = 0;
    target->phase = TARGET_COMPARE;
    renew_election(v);
}

static bool compare_chunk(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct selected_target *target = &transition(v)->target;
    uint64_t overlap_end = target->next + target->entry_count;
    if (overlap_end > p->written_end)
        overlap_end = p->written_end;
    if (target->next >= overlap_end) {
        target->phase = TARGET_APPEND;
        return true;
    }
    /* append_offset counts the entries proven equal so far, from the cache
     * or from earlier comparison loads; the divergence, if any, is the first
     * entry past it. The overlap is bounded by the chunk, which is bounded
     * by batch_entries, so the count below fits. */
    uint32_t overlap = (uint32_t)(overlap_end - target->next);
    /* A comparison load in flight answers for the entries at
     * append_offset: nothing moves until it completes, or a concurrent
     * load that cached those entries would let the chunk be replaced and
     * the stale answer be compared at the new chunk's offset. */
    if (target->compare_id != 0)
        return false;
    while (target->append_offset < overlap) {
        const struct vsr_entry *entry = &target->entries[target->append_offset];
        struct vsr_log_slot *local = vsr_protocol_log_find(v, entry->op);
        if (local == NULL)
            break;
        if (!vsr_entry_equal(&local->entry, entry)) {
            if (entry->op <= p->stable_commit) {
                vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
                return true;
            }
            target->phase = TARGET_APPEND;
            return true;
        }
        target->append_offset++;
    }
    if (target->append_offset == overlap) {
        target->phase = TARGET_APPEND;
        return true;
    }
    return target_load(v, v->status.stored_sequence,
                       target->next + target->append_offset, overlap_end,
                       overlap - target->append_offset, TAG_COMPARE_LOAD,
                       &target->compare_id);
}

static bool append_chunk(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct selected_target *target = &transition(v)->target;
    if (target->sequence != 0 && p->safe_sequence < target->sequence)
        return false;
    target->sequence = 0;
    uint32_t count = target->entry_count - target->append_offset;
    const struct vsr_entry *entries =
        count != 0 ? target->entries + target->append_offset : NULL;
    const bool replace = count != 0 && entries[0].op < p->written_end;
    /* Only what fits is taken; the rest is fetched again once there is room. An
     * entry that replaces one takes room too, since only the host knows when
     * the one it replaces gives any back. With room for none, the TRUNCATE
     * goes alone: the host counts the replaced entries until they are gone, and
     * may report no room before that (decisions/transfer-keeps-suffix). */
    while (count != 0 && !vsr_protocol_entry_room(v, count))
        count--;
    const uint32_t taken = target->append_offset + count;
    uint64_t next = target->next + taken;
    if (count != 0 || replace) {
        if (entries[0].op > p->written_end ||
            entries[0].op <= p->stable_commit) {
            vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
            return true;
        }
        struct vsr_hard_state hard;
        vsr_protocol_hard(v, &hard);
        uint64_t committed = target->state.committed;
        if (committed >= next)
            committed = next - 1;
        if (committed < p->stable_commit)
            committed = p->stable_commit;
        hard.committed = committed;
        vsr_transition_hard(v, &hard);
        struct vsr_change changes[3];
        uint32_t changed = 0;
        if (replace)
            changes[changed++] =
                (struct vsr_change){VSR_STORE_TRUNCATE, 0, entries[0].op, NULL};
        if (count != 0)
            changes[changed++] = (struct vsr_change){VSR_STORE_APPEND, count,
                                                     entries[0].op, entries};
        changes[changed++] =
            (struct vsr_change){VSR_STORE_HARD_STATE, 1, 0, &hard};
        uint64_t sequence;
        if (!vsr_protocol_store(v, changes, changed, &target->entries_lease,
                                count != 0 ? 1 : 0, next, committed, 0,
                                &sequence))
            return false;
        if (replace)
            reject_discarded_routes(v, entries[0].op);
        p->written_end = p->log_end = next;
        p->desired_commit = committed;
        p->hard_sequence = sequence;
        p->hard_dirty = false;
        target->sequence = sequence;
        /* Cache insertion is optional: the indexed store is authoritative and
         * the source lease is already pinned by STORE until it is readable. */
        for (uint32_t i = 0; i < count; i++)
            (void)vsr_protocol_log_put(v, &entries[i], target->entries_lease,
                                       sequence);
    }
    for (uint32_t i = 0; i < taken; i++)
        if (target->entries[i].type == VSR_REQUEST_RECONFIGURE &&
            target->entries[i].epoch == v->status.epoch)
            p->proposed_boundary = target->entries[i].op;
    target->next = next;
    vsr_lease_release(v, target->entries_lease);
    target->entries_lease = VSR_INDEX_NONE;
    target->entries = NULL;
    target->entry_count = target->append_offset = 0;
    target->phase = TARGET_FETCH;
    return true;
}

static bool drain_phase(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct selected_target *target = &transition(v)->target;
    if (p->safe_sequence + 1 != p->next_sequence || p->application_busy ||
        p->results_pending || p->log_loading)
        return false;
    if (p->log_end > p->written_end) {
        /* Unissued old-view proposals were never endorsed and may go. */
        reject_discarded_routes(v, p->written_end);
        p->log_end = p->written_end;
    }
    /* No truncation happens here: the previous suffix is kept until the
     * comparison proves a divergence. A transfer can be interrupted by
     * another view, and truncating a matching quorum-endorsed prefix now
     * would then advertise an incomplete log with its previous last normal
     * view. The divergent uncommitted tail goes in two places instead:
     * append_chunk replaces the suffix from the first differing uncommitted
     * entry in one TRUNCATE+APPEND transaction, or by the TRUNCATE alone
     * without room for that entry, and fetch_phase truncates whatever extends
     * past the selected log end once the fetch cursor reaches it. A RESTORE
     * issued by snapshot_phase precedes both, so the suffix it retains is
     * validated by that same comparison; the retained entries
     * below the fetch cursor are committed or covered by an anchor this
     * replica holds and are never divergent. */
    target->phase = TARGET_SNAPSHOT;
    return true;
}

/* Whether a transfer that rebuilds may go back to this replica's own checkpoint
 * and log where the offer has a newer checkpoint: a RESTORE of that one drops
 * the client records above it, and the replay would store them all again. Not once
 * an earlier round has come as far as a CHECK_EPOCH that holds the application:
 * it lacked the room to end, and only the newer checkpoint gets past that. */
static bool keeps_history(const struct vsr *v)
{
    return transition_const(v)->target.goal == TARGET_RECOVERY &&
           full_member(v) && v->status.role == VSR_MEMBER_FULL && !held(v) &&
           vsr_checkpoint_rebuilds(v);
}

/* Whether the application has what a rebuilding transfer would install: an
 * earlier round, or the replay after a start, has brought it from this replica's
 * own checkpoint to there or past it, by entries known to be committed. */
static bool application_ahead(const struct vsr *v,
                              const struct vsr_checkpoint *existing,
                              const struct vsr_checkpoint *chosen)
{
    return v->status.role == VSR_MEMBER_FULL && v->status.applied != 0 &&
           (transition_const(v)->rebuilt || keeps_history(v)) &&
           vsr_checkpoint_rebuilds(v) &&
           (existing == NULL || v->status.applied >= existing->op) &&
           (chosen == NULL || v->status.applied >= chosen->op);
}

/* Ask for a single entry name before discarding anything, or before fetching a
 * suffix. If the retained revision no longer answers, start selection again. */
static bool send_probe(struct vsr *v, uint64_t op)
{
    struct selected_target *target = &transition(v)->target;
    if (target->waiting) {
        if (!expired(v, target->retry_at) ||
            !vsr_operation_available(v, VSR_OP_SEND, 0))
            return false;
        if (target->unanswered == TARGET_PATIENCE - 1) {
            restart_selection(v);
            return true;
        }
    }
    struct vsr_fetch request = {
        .revision = target->state.revision,
        .first = op,
        .end = op + 1,
        .max_bytes =
            v->options.limits.command_bytes + v->options.limits.manifest_bytes,
        .max_entries = 1,
    };
    if (!vsr_protocol_nonce(v, &request.nonce))
        return true;
    if (!send_control(v, target->source, VSR_MSG_GET_STATE, 0, &request, NULL,
                      0))
        return false;
    target->request = request;
    if (target->waiting)
        target->unanswered++;
    target->waiting = true;
    target->retry_at = vsr_after(v, v->options.retry_ns);
    return true;
}

static bool remote_base_proof(struct vsr *v,
                              const struct vsr_checkpoint *checkpoint)
{
    struct selected_target *target = &transition(v)->target;
    target->probe_epoch = anchor_epoch(checkpoint);
    target->probe_view = checkpoint->view;
    return send_probe(v, checkpoint->op);
}

/* Compare the name that closes the later of the two checkpoints. Never
 * infer a match from the local commitment, even for an older donor image. */
static bool foreign_snapshot(struct vsr *v, uint32_t role,
                             const struct vsr_checkpoint *existing,
                             uint32_t existing_lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct selected_target *target = &transition(v)->target;
    const struct vsr_checkpoint *donor = target->state.checkpoint;
    if (target->anchor == ANCHOR_UNKNOWN) {
        if (existing == NULL || existing->op > target->state.committed ||
            (role == VSR_MEMBER_FULL && v->status.role != VSR_MEMBER_FULL)) {
            target->anchor = ANCHOR_MISSING;
        } else if (donor == NULL || donor->op < existing->op) {
            if (existing->op >= target->state.log_begin)
                return remote_base_proof(v, existing);
            target->anchor = ANCHOR_MISSING;
        } else if (donor->op == existing->op) {
            target->anchor =
                donor->view == existing->view &&
                        anchor_epoch(donor) == anchor_epoch(existing)
                    ? ANCHOR_RETAINED
                    : ANCHOR_MISSING;
        } else if (donor->op >= p->readable_begin &&
                   donor->op < p->written_end) {
            const struct vsr_log_slot *slot =
                vsr_protocol_log_find(v, donor->op);
            if (slot == NULL) {
                if (target->anchor_id != 0)
                    return false;
                return target_load(v, v->status.stored_sequence, donor->op,
                                   donor->op + 1, 1, TAG_ANCHOR_LOAD,
                                   &target->anchor_id);
            }
            target->anchor = anchor_retained(&slot->entry, donor)
                                 ? ANCHOR_RETAINED
                                 : ANCHOR_MISSING;
        } else {
            target->anchor = ANCHOR_MISSING;
        }
    }
    bool own = target->anchor == ANCHOR_RETAINED;
    int result = vsr_checkpoint_restore_base(
        v, own ? existing : donor, own ? existing_lease : target->lease,
        own ? v->options.replica : target->source, role);
    if (result == VSR_AGAIN)
        return false;
    if (result != VSR_OK) {
        restart_selection(v);
        return true;
    }
    target->snapshot_started = target->snapshot_adopted = true;
    return true;
}

static bool snapshot_phase(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct selected_target *target = &transition(v)->target;
    if (!target->snapshot_started) {
        /* The adoption below ends in the role it begins with, and that one is
         * about to change. */
        if (vsr_epochs_settling(v))
            return false;
        uint32_t existing_lease;
        const struct vsr_checkpoint *existing =
            vsr_checkpoint_published(v, &existing_lease);
        const struct vsr_checkpoint *checkpoint = target->state.checkpoint;
        uint32_t role = v->status.role;
        /* A handoff or a recovery in a handoff rebuilds the role the
         * learned membership assigns: a promoted witness reconstructs
         * application state before it can vote as a full member. */
        if ((target->goal == TARGET_EPOCH || target->goal == TARGET_RECOVERY) &&
            full_member(v))
            role = VSR_MEMBER_FULL;
        if (target->foreign)
            return foreign_snapshot(v, role, existing, existing_lease);
        const bool newer = checkpoint != NULL &&
                           (existing == NULL || checkpoint->op > existing->op);
        bool adopt = target->rebuild || newer;
        /* A full member whose application already reached the selected
         * checkpoint keeps its state: INSTALL establishes the application
         * boundary before suffix replay, never behind entries a running
         * application has applied. The fetch cursor still starts at the
         * donor's retained log, which covers everything past its anchor. */
        if (adopt && !target->rebuild && role == VSR_MEMBER_FULL &&
            checkpoint->op <= v->status.applied)
            adopt = false;
        /* A replica keeps a prefix it can vouch for instead of copying the
         * donor's newer checkpoint: one that ends in the very entry the
         * checkpoint closes with and, on a witness, any known-committed one.
         * The donor cannot resend entries behind its checkpoint, so that check
         * reads the local copy here rather than in the ordinary chunk
         * comparison. A full member then applies the prefix from its own log,
         * which begins no later than past what it applied, or past its own
         * checkpoint when it rebuilds. It must not depend on the image: a
         * witness can offer a checkpoint whose only image was lost with its
         * owner. A replica that changes role takes the image, so a promoted
         * witness still installs it. */
        if (adopt && newer && (!target->rebuild || keeps_history(v)) &&
            (role == VSR_MEMBER_FULL || checkpoint->op > p->stable_commit) &&
            checkpoint->op >= p->readable_begin &&
            checkpoint->op < p->written_end &&
            target->anchor == ANCHOR_UNKNOWN) {
            const struct vsr_log_slot *slot =
                vsr_protocol_log_find(v, checkpoint->op);
            if (slot == NULL) {
                if (target->anchor_id != 0)
                    return false;
                return target_load(v, v->status.stored_sequence, checkpoint->op,
                                   checkpoint->op + 1, 1, TAG_ANCHOR_LOAD,
                                   &target->anchor_id);
            }
            target->anchor = anchor_retained(&slot->entry, checkpoint)
                                 ? ANCHOR_RETAINED
                                 : ANCHOR_MISSING;
            return true;
        }
        if ((target->anchor == ANCHOR_RETAINED && !target->rebuild) ||
            (role == VSR_MEMBER_WITNESS &&
             (checkpoint == NULL || checkpoint->op <= p->stable_commit)))
            adopt = false;
        /* The replica's own checkpoint, or none at all, stands in for the
         * selected one when the log holds what lies between them. A newer one
         * covers an older selected checkpoint too, but never beyond the
         * selected committed floor. */
        uint32_t lease = target->lease;
        uint64_t peer = target->source;
        if (target->anchor == ANCHOR_RETAINED ||
            (existing != NULL && v->status.role == VSR_MEMBER_FULL &&
             (checkpoint == NULL || existing->op > checkpoint->op) &&
             existing->op <= target->state.committed)) {
            checkpoint = existing;
            lease = existing_lease;
            peer = v->options.replica;
        }
        if (adopt && role == VSR_MEMBER_FULL &&
            application_ahead(v, existing, checkpoint))
            adopt = false;
        if (adopt) {
            int result = vsr_checkpoint_adopt(v, checkpoint, lease, peer, role);
            if (result == VSR_AGAIN)
                return false;
            if (result != VSR_OK) {
                restart_selection(v);
                return true;
            }
            target->snapshot_adopted = true;
        }
        target->snapshot_started = true;
        if (adopt)
            return true;
    }
    if (vsr_checkpoint_busy(v))
        return false;
    if (target->snapshot_adopted &&
        vsr_checkpoint_adoption_status(v) != VSR_OK) {
        restart_selection(v);
        return true;
    }
    if (target->rebuild)
        transition(v)->rebuilt = true;
    if (target->foreign) {
        struct vsr_transition *t = transition(v);
        if (t->committed_floor < p->stable_commit)
            t->committed_floor = p->stable_commit;
        /* With our older image, a matched donor anchor proves the retained
         * range through it too; the donor can't send those entries. */
    }
    target->next = p->log_begin > target->state.log_begin
                       ? p->log_begin
                       : target->state.log_begin;
    uint32_t lease;
    const struct vsr_checkpoint *checkpoint =
        vsr_checkpoint_published(v, &lease);
    if (checkpoint != NULL && target->next <= checkpoint->op)
        target->next = checkpoint->op + 1;
    /* A warmed learner already holds the committed prefix, which every
     * offer shares; only its suffix can differ from the donor's. */
    if (target->goal == TARGET_WARM && !target->rebuild &&
        target->next <= p->stable_commit)
        target->next = p->stable_commit + 1;
    if (target->next > target->state.log_end) {
        vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
        return true;
    }
    if (target->foreign && p->written_end > target->next) {
        target->prefix_lo = target->next;
        target->prefix_hi = p->written_end < target->state.log_end
                                ? p->written_end
                                : target->state.log_end;
        target->prefix_at_end = true;
        target->phase = TARGET_PREFIX;
    } else {
        target->phase = TARGET_FETCH;
    }
    return true;
}

static bool prefix_phase(struct vsr *v)
{
    struct selected_target *target = &transition(v)->target;
    if (target->prefix_lo == target->prefix_hi) {
        target->next = target->prefix_lo;
        target->phase = TARGET_FETCH;
        return true;
    }
    if (target->waiting || target->prefix_probe_ready)
        return send_probe(v, target->probe_op);
    uint64_t op =
        target->prefix_at_end
            ? target->prefix_hi - 1
            : target->prefix_lo + (target->prefix_hi - target->prefix_lo) / 2;
    const struct vsr_log_slot *slot = vsr_protocol_log_find(v, op);
    if (slot == NULL) {
        if (target->anchor_id != 0)
            return false;
        return target_load(v, v->status.stored_sequence, op, op + 1, 1,
                           TAG_ANCHOR_LOAD, &target->anchor_id);
    }
    target->probe_op = op;
    target->probe_epoch = slot->entry.epoch;
    target->probe_view = slot->entry.view;
    return send_probe(v, op);
}

/* The next entries to fetch would have to be stored, and there is no room. */
static bool target_starves(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct selected_target *target = &transition_const(v)->target;
    return target->active && target->phase == TARGET_FETCH &&
           (target->sequence == 0 || p->safe_sequence >= target->sequence) &&
           target->next < target->state.log_end &&
           target->next >= p->written_end && vsr_protocol_short(v);
}

/* Whether a transfer that doesn't fit still applies what it has proven: every
 * entry that it may, also past the boundary of a handoff. */
static bool target_replays(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return v->status.role == VSR_MEMBER_FULL &&
           (p->stable_commit < p->desired_commit || replays(v));
}

/* Whether the wait for room ends by itself. A primary elect goes on until its
 * election timer makes it the next member's turn: a view that ends sooner costs
 * every member a record. */
static bool target_gives_up(const struct vsr *v)
{
    return target_starves(v) && !target_replays(v) &&
           !vsr_checkpoint_relief(v) && !vsr_checkpoint_busy(v) &&
           transition_const(v)->target.goal != TARGET_PRIMARY;
}

/* A transfer that doesn't fit. Every entry below next is the source's, compared
 * or vouched for by the retained anchor, so it is committed as far as the source
 * says. This replica applies it through there and takes a checkpoint of it, and
 * the fetch then goes on where it stands: past every committed entry, so past
 * that checkpoint. If that makes no room, or nothing more is committed, the next
 * round asks how far the source is by then. */
static bool starve(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct selected_target *target = &transition(v)->target;
    target->waiting = false;
    if (v->status.role == VSR_MEMBER_FULL) {
        uint64_t proven = target->state.committed;
        if (proven >= target->next)
            proven = target->next - 1;
        if (p->desired_commit < proven) {
            p->desired_commit = proven;
            p->hard_dirty = true;
            p->replay = true;
            return true;
        }
        if (!p->replay && !applied_through(v, applied_limit(v))) {
            p->replay = true;
            return true;
        }
    }
    if (!target_gives_up(v)) {
        target->room_at = VSR_NO_DEADLINE;
        return false;
    }
    if (target->room_at == VSR_NO_DEADLINE) {
        target->room_at = vsr_after(v, v->options.retry_ns);
        return v->time_set;
    }
    if (!expired(v, target->room_at))
        return false;
    restart_selection(v);
    return true;
}

static bool fetch_phase(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    struct selected_target *target = &t->target;
    if (target->sequence != 0 && p->safe_sequence < target->sequence)
        return false;
    target->sequence = 0;
    if (target->next == target->state.log_end) {
        if (p->written_end > target->state.log_end) {
            struct vsr_hard_state hard;
            vsr_protocol_hard(v, &hard);
            hard.committed = target->state.committed;
            if (hard.committed < t->committed_floor)
                hard.committed = t->committed_floor;
            vsr_transition_hard(v, &hard);
            struct vsr_change changes[2] = {
                {VSR_STORE_TRUNCATE, 0, target->state.log_end, NULL},
                {VSR_STORE_HARD_STATE, 1, 0, &hard},
            };
            if (!vsr_protocol_store(v, changes, 2, NULL, 0,
                                    target->state.log_end, hard.committed, 0,
                                    &target->sequence))
                return false;
            reject_discarded_routes(v, target->state.log_end);
            p->written_end = p->log_end = target->state.log_end;
            p->desired_commit = hard.committed;
            p->hard_sequence = target->sequence;
            p->hard_dirty = false;
            return true;
        }
        if (p->written_end != target->state.log_end) {
            vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
            return true;
        }
        uint64_t committed = target->state.committed;
        if (committed < t->committed_floor)
            committed = t->committed_floor;
        p->desired_commit = committed;
        if (p->stable_commit < committed)
            p->hard_dirty = true;
        p->replay = true;
        target->phase = TARGET_REPLAY;
        return true;
    }
    if (target->load_id != 0)
        return false;
    if (target_starves(v))
        return starve(v);
    target->room_at = VSR_NO_DEADLINE;
    if (target->waiting && !expired(v, target->retry_at))
        return false;
    /* A refused SEND asked the source nothing, so it cannot count as one more
     * fetch that went unanswered. */
    if (target->source != v->options.replica &&
        !vsr_operation_available(v, VSR_OP_SEND, 0))
        return false;
    if (target->waiting && target->source != v->options.replica &&
        (target->goal == TARGET_EPOCH || target->goal == TARGET_WARM)) {
        if (target->unanswered < TARGET_PATIENCE)
            target->unanswered++;
        if (target->unanswered >= TARGET_PATIENCE) {
            restart_selection(v);
            return true;
        }
    }
    uint32_t entries;
    uint64_t bytes = fetch_budget(v, &entries);
    if (target->source == v->options.replica) {
        return target_load(v, target->state.revision.sequence, target->next,
                           target->state.log_end, entries, TAG_TARGET_LOAD,
                           &target->load_id);
    }
    struct vsr_fetch request = {
        .revision = target->state.revision,
        .first = target->next,
        .end = target->state.log_end,
        .max_bytes = bytes,
        .max_entries = entries,
    };
    if (!vsr_protocol_nonce(v, &request.nonce))
        return true;
    uint32_t type =
        target->goal == TARGET_PRIMARY || target->goal == TARGET_BACKUP
            ? VSR_MSG_GET_LOG
            : VSR_MSG_GET_STATE;
    if (!send_control(v, target->source, type, 0, &request, NULL, 0))
        return false;
    target->request = request;
    target->waiting = true;
    target->retry_at = vsr_after(v, v->options.retry_ns);
    return true;
}

static bool replay_phase(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    struct selected_target *target = &t->target;
    if (!hard_safe(v) || p->stable_end != target->state.log_end ||
        p->stable_commit < t->committed_floor || p->results_pending ||
        p->application_busy || vsr_checkpoint_busy(v))
        return false;
    if (!replayed(v) || vsr_checkpoint_relief(v))
        return false;
    /* The old epoch is over, and entering the next one ends this round. */
    if (vsr_epochs_waiting(v))
        return false;
    /* The recovered log ends in a RECONFIGURE of this epoch. The boundary may
     * have been committed before the crash, and this replica may have voted in
     * the epoch it starts. Completing here would let the replica enter that
     * epoch directly, without what it acknowledged there, so the recovery
     * stays owed.
     *
     * While the boundary isn't known to be committed, ask again: the members
     * that could tell have left for the next epoch, and those that answered
     * settle it without this vote. Once it is, commit notification reaches it
     * and the epoch module restarts the recovery in the next epoch. A full
     * member of the group is held above until that notification. A witness
     * isn't, so it waits here. */
    if (target->goal == TARGET_RECOVERY && p->proposed_boundary != 0 &&
        (!target->foreign || p->proposed_boundary <= p->stable_commit)) {
        if (p->proposed_boundary <= p->stable_commit)
            return false;
        restart_selection(v);
        return true;
    }
    /* This replica holds to its end a history that q members answered with. If no
     * RECONFIGURE of the epoch is in it, the epoch hadn't ended when this run
     * began, and no earlier run voted in a later one. A committed one is found
     * by commit notification, which enters the next epoch, still owing. The
     * record follows: a crash before it is safe owes as before. */
    if (target->settles) {
        if (p->notified_commit < p->stable_commit)
            return false;
        if (p->proposed_boundary == 0) {
            t->recovery_owed = VSR_OWED_NONE;
            p->hard_dirty = true;
        }
    }
    bool handoff = target->goal == TARGET_EPOCH ||
                   (target->goal == TARGET_RECOVERY &&
                    p->epoch.phase == VSR_EPOCH_TRANSFERRING);
    if ((target->goal == TARGET_WARM && !target->foreign) || handoff) {
        /* A quorum recovery run inside a handoff installed the highest
         * view primary's complete history: the replica is now qualified
         * to vote and hands the epoch module the installation, which
         * persists NORMAL together with phase INSTALLED. */
        if (target->goal == TARGET_RECOVERY)
            t->recovery_owed = VSR_OWED_NONE;
        /* Only with the whole history does the replica stand where the donor
         * last was NORMAL (decisions/handoff-takes-any-donors-history). */
        if (target->goal == TARGET_EPOCH) {
            v->status.view = target->state.last_normal_view;
            v->status.primary = vsr_primary(&p->current, v->status.view);
            p->hard_dirty = true;
            vsr_changed(v);
        }
        if (target->foreign) {
            t->installed_foreign = true;
            t->installed_survived = target->state.survived;
            t->installed_origin = target->state.origin;
        }
        end_transfer(v, handoff ? VSR_STATE_TRANSITIONING : VSR_STATE_WARMING);
        return true;
    }
    target->phase = TARGET_NORMAL; /* vsr_transition_issued says the rest. */
    struct vsr_hard_state hard;
    vsr_protocol_hard(v, &hard);
    hard.last_normal_view = v->status.view;
    hard.committed = p->stable_commit;
    if (target->foreign) {
        hard.survived = target->state.survived;
        hard.origin = target->state.origin;
        hard.partial = 0;
    }
    struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    if (!vsr_protocol_store(v, &change, 1, NULL, 0, p->written_end,
                            p->stable_commit, 0, &target->sequence)) {
        target->phase = TARGET_REPLAY;
        return false;
    }
    if (!target->foreign)
        p->last_normal_view = v->status.view;
    p->hard_sequence = target->sequence;
    p->hard_dirty = false;
    return true;
}

static bool normal_phase(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    struct selected_target *target = &t->target;
    if (p->safe_sequence < target->sequence)
        return false;
    if (target->foreign) {
        p->last_normal_view = v->status.view;
        p->survived = target->state.survived;
        p->origin = target->state.origin;
        p->partial = 0;
        vsr_protocol_history_installed(v);
    }
    if (target->goal == TARGET_WARM) {
        end_transfer(v, VSR_STATE_WARMING);
        vsr_changed(v);
        return true;
    }
    bool primary = target->goal == TARGET_PRIMARY;
    if (target->goal == TARGET_RECOVERY)
        t->recovery_owed = VSR_OWED_NONE;
    end_replay(v);
    clear_target(v);
    clear_best(v);
    offer_unreference(v, t->local_offer);
    t->local_offer = VSR_INDEX_NONE;
    t->round = ROUND_NONE;
    t->rebuilt = false;
    t->start_pending = primary;
    t->ack_pending = !primary;
    for (uint32_t i = 0; i < p->current.count; i++)
        t->peers[i].start_sent = false;
    vsr_protocol_normal(v);
    return true;
}

static bool target_poll(struct vsr *v)
{
    struct selected_target *target = &transition(v)->target;
    if (!target->active)
        return false;
    switch (target->phase) {
    case TARGET_DRAIN:
        return drain_phase(v);
    case TARGET_SNAPSHOT:
        return snapshot_phase(v);
    case TARGET_PREFIX:
        return prefix_phase(v);
    case TARGET_COMPARE:
        return compare_chunk(v);
    case TARGET_APPEND:
        return append_chunk(v);
    case TARGET_FETCH:
        return fetch_phase(v);
    case TARGET_REPLAY:
        return replay_phase(v);
    case TARGET_NORMAL:
        return normal_phase(v);
    default:
        return false;
    }
}

static bool receive_chunk(struct vsr *v, const struct vsr_message *message,
                          const struct vsr_state_chunk *chunk, uint32_t lease)
{
    struct selected_target *target = &transition(v)->target;
    bool probe = target->foreign && (target->phase == TARGET_SNAPSHOT ||
                                     target->phase == TARGET_PREFIX);
    if (!target->active || (!probe && target->phase != TARGET_FETCH) ||
        !target->waiting || message->from != target->source ||
        !vsr_nonce_equal(chunk->nonce, target->request.nonce) ||
        chunk->first != target->request.first)
        return false;
    if (message->type == VSR_MSG_STATE_UNAVAILABLE) {
        if (chunk->next != chunk->first || chunk->state.entries.count != 0)
            return false;
        restart_selection(v);
        return true;
    }
    if (!same_offer(&target->state, &chunk->state) ||
        chunk->next <= chunk->first || chunk->next > target->request.end ||
        chunk->next - chunk->first != chunk->state.entries.count ||
        chunk->state.entries.count > target->request.max_entries)
        return false;
    uint64_t remaining = target->request.max_bytes;
    uint64_t manifest = chunk->state.checkpoint == NULL
                            ? 0
                            : chunk->state.checkpoint->manifest.size;
    if (manifest > remaining)
        return false;
    remaining -= manifest;
    for (uint32_t i = 0; i < chunk->state.entries.count; i++) {
        const struct vsr_entry *entry = &chunk->state.entries.entries[i];
        if (entry->op != chunk->first + i)
            return false;
        if (entry->type == VSR_REQUEST_COMMAND) {
            uint64_t bytes = ((const struct vsr_blob *)entry->body)->size;
            if (bytes > remaining)
                return false;
            remaining -= bytes;
        }
    }
    if (probe) {
        const struct vsr_entry *entry = chunk->state.entries.entries;
        bool match = entry->epoch == target->probe_epoch &&
                     entry->view == target->probe_view;
        target->waiting = false;
        target->unanswered = 0;
        target->prefix_probe_ready = false;
        if (target->phase == TARGET_SNAPSHOT) {
            target->anchor = match ? ANCHOR_RETAINED : ANCHOR_MISSING;
        } else {
            target->prefix_at_end = false;
            if (match) {
                target->prefix_lo = entry->op + 1;
                if (entry->type == VSR_REQUEST_RECONFIGURE &&
                    entry->epoch == v->status.epoch)
                    vsr_protocol(v)->proposed_boundary = entry->op;
            } else {
                target->prefix_hi = entry->op;
            }
        }
        return true;
    }
    take_chunk(v, chunk->state.entries.entries, chunk->state.entries.count,
               lease);
    return true;
}

static bool send_recovery_response(struct vsr *v, uint64_t peer,
                                   struct vsr_nonce nonce)
{
    struct vsr_transition *t = transition(v);
    struct vsr_recovery recovery = {nonce, NULL};
    uint32_t lease = VSR_INDEX_NONE;
    uint32_t index = VSR_INDEX_NONE;
    uint64_t number = vsr_protocol(v)->stable_end - 1;
    if (v->status.primary == v->options.replica) {
        index = offer_current(v);
        if (index == VSR_INDEX_NONE)
            return false;
        recovery.state = &t->offers[index].state;
        lease = t->offers[index].lease;
        number = recovery.state->log_end - 1;
    }
    return send_offer(v, peer, VSR_MSG_RECOVERY_RESPONSE, number, &recovery,
                      &lease, 1, index);
}

static bool recover_response_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (!vsr_protocol_ready(v))
        return false;
    for (uint32_t i = 0; i < p->current.count; i++) {
        struct round_peer *peer = &t->peers[i];
        if (!peer->reply_pending || i == p->self)
            continue;
        if (!send_recovery_response(v, p->current.members[i].id,
                                    peer->reply_nonce))
            return false;
        peer->reply_pending = false;
        return true;
    }
    if (t->learner_peer == 0 ||
        !send_recovery_response(v, t->learner_peer, t->learner_nonce))
        return false;
    t->learner_peer = 0;
    return true;
}

/* Starts a voting round. At this moment the primary holds START_VIEW_CHANGE
 * from q members, so each of them was in the view before the nonce existed; a
 * vote that echoes it, cast by the run that called, proves the voter was there
 * all the while. */
static void begin_voting(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (!vsr_protocol_nonce(v, &t->view_nonce))
        return;
    clear_best(v);
    for (uint32_t i = 0; i < VSR_MAX_MEMBERS; i++)
        t->peers[i].dvc = t->peers[i].svc_sent = false;
    t->voting = true;
}

static bool view_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    /* A member that waits for its disk calls and votes in no view change; it
     * still records the calls it receives (decisions/stuck-disk-stands-aside).
     */
    if (t->target.active || t->round != ROUND_VIEW || !hard_safe(v) ||
        vsr_protocol_aside(v))
        return false;
    if (t->retry_at == VSR_NO_DEADLINE && v->time_set)
        t->retry_at = v->now;
    if (expired(v, t->retry_at)) {
        for (uint32_t i = 0; i < p->current.count; i++)
            t->peers[i].svc_sent = false;
        t->dvc_sent = false;
        t->retry_at = vsr_after(v, v->options.retry_ns);
    }
    if (p->self == VSR_INDEX_NONE)
        return false;
    t->peers[p->self].svc = true;
    uint32_t svc = 0, dvc = 0;
    for (uint32_t i = 0; i < p->current.count; i++) {
        if (t->peers[i].svc)
            svc++;
        if (t->peers[i].dvc)
            dvc++;
    }
    const bool primary = v->status.primary == v->options.replica;
    const uint32_t quorum = p->current.count - p->current.faults;
    /* The called view: the round's election timer runs from its q-th call,
     * its own among them, once per round, so a member that hears nobody
     * stays in its view (decisions/view-called-by-quorum). */
    if (svc >= quorum && t->election_at == VSR_NO_DEADLINE)
        t->election_at = vsr_after(v, v->options.view_timeout_ns);
    if (primary && !t->voting && svc >= quorum) {
        begin_voting(v);
        return true;
    }
    for (uint32_t i = 0; i < p->current.count; i++) {
        if (i == p->self || t->peers[i].svc_sent)
            continue;
        if (!send_control(v, p->current.members[i].id,
                          VSR_MSG_START_VIEW_CHANGE, 0, &t->view_nonce, NULL,
                          0))
            return false;
        t->peers[i].svc_sent = true;
        return true;
    }
    if (svc < quorum)
        return false;
    if (t->local_offer == VSR_INDEX_NONE) {
        uint32_t index = offer_current(v);
        if (index == VSR_INDEX_NONE)
            return false;
        offer_reference(v, index);
        t->local_offer = index;
        return true;
    }
    struct retained_offer *offer = &t->offers[t->local_offer];
    if (primary) {
        if (!t->peers[p->self].dvc) {
            t->peers[p->self].dvc = true;
            consider_offer(v, v->options.replica, &offer->state, VSR_INDEX_NONE,
                           t->local_offer);
            dvc++;
        }
        if (dvc >= quorum) {
            select_best(v, TARGET_PRIMARY, false);
            return true;
        }
        return false;
    }
    const struct round_peer *caller =
        &t->peers[vsr_member_index(&p->current, v->status.primary)];
    if (t->dvc_sent || !caller->svc)
        return false;
    const struct vsr_recovery vote = {caller->call, &offer->state};
    if (!send_offer(v, v->status.primary, VSR_MSG_DO_VIEW_CHANGE,
                    offer->state.log_end - 1, &vote, &offer->lease, 1,
                    t->local_offer))
        return false;
    t->dvc_sent = true;
    return true;
}

/* A witness that lost its state may have been in every quorum that committed
 * the prefix behind the offered checkpoint. It recovers only the name of that
 * prefix, so until f + 1 full members hold it, one more loss within f could
 * take the last copy. The current group's role counts: a demoted member that
 * restarts from an earlier seed still has its old one in status.role. */
static bool prefix_held(const struct vsr *v,
                        const struct vsr_checkpoint *anchor)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    const struct vsr_transition *t = transition_const(v);
    if (anchor == NULL || p->self == VSR_INDEX_NONE ||
        p->current.members[p->self].role != VSR_MEMBER_WITNESS)
        return true;
    uint32_t holders = 0;
    for (uint32_t i = 0; i < p->current.count; i++)
        if (i != p->self && t->peers[i].recovered &&
            p->current.members[i].role == VSR_MEMBER_FULL &&
            t->peers[i].stored >= anchor->op)
            holders++;
    return holders > p->current.faults;
}

/* Whether a learner's ROUND_SETTLE asks: not once it has selected, nor while the
 * descriptor of a later epoch waits for its fence. */
static bool settling(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    return t->round == ROUND_SETTLE && !t->target.active &&
           v->status.state == VSR_STATE_WARMING;
}

/* An intact history that never voted in this number needs only the new
 * primary, unless it promised a higher ballot. A lost store needs its own
 * promise in this number as evidence that it did not vote here before. */
static bool primary_enough(const struct vsr *v, uint64_t view)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    if (!foreign_view(v, view) || p->promised > view)
        return false;
    return transition_const(v)->recovery_owed != VSR_OWED_STORE ||
           VSR_VIEW_RESTART(p->promised) == VSR_VIEW_RESTART(view);
}

/* A recovery, and a learner's round that settles one. */
static bool recovery_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (t->target.active || (t->round != ROUND_RECOVERY && !settling(v)) ||
        !hard_safe(v) || round_pauses(v))
        return false;
    uint32_t count = 0;
    for (uint32_t i = 0; i < p->current.count; i++)
        if (i != p->self && t->peers[i].recovered)
            count++;
    uint64_t primary = vsr_primary(&p->current, t->highest_view);
    uint32_t index = vsr_member_index(&p->current, primary);
    bool foreign = foreign_view(v, t->highest_view);
    if ((count >= p->current.count - p->current.faults ||
         primary_enough(v, t->highest_view)) &&
        index != VSR_INDEX_NONE && index != p->self &&
        t->peers[index].recovered && t->best_present &&
        t->best_source == primary && t->best.view == t->highest_view &&
        (foreign || prefix_held(v, t->best.checkpoint))) {
        if (t->round == ROUND_SETTLE) {
            t->warm_at = VSR_NO_DEADLINE;
            select_best(v, TARGET_WARM, !t->warmed);
            t->target.settles = true;
            return true;
        }
        /* q members answered from below the stored view, so no vote cast there
         * before the crash can count any more. */
        if (t->highest_view < v->status.view) {
            v->status.view = t->highest_view;
            v->status.primary = primary;
            p->hard_dirty = true;
            vsr_changed(v);
        }
        select_best(v, TARGET_RECOVERY, true);
        return true;
    }
    if (t->retry_at == VSR_NO_DEADLINE && v->time_set)
        t->retry_at = v->now;
    if (expired(v, t->retry_at)) {
        for (uint32_t i = 0; i < p->current.count; i++)
            t->peers[i].recovery_sent = false;
        t->retry_at = vsr_after(v, v->options.retry_ns);
    }
    for (uint32_t i = 0; i < p->current.count; i++) {
        if (i == p->self || t->peers[i].recovery_sent)
            continue;
        struct vsr_recovery request = {t->recovery_nonce, NULL};
        if (!send_control(v, p->current.members[i].id, VSR_MSG_RECOVERY, 0,
                          &request, NULL, 0))
            return false;
        t->peers[i].recovery_sent = true;
        return true;
    }
    return false;
}

/* Fills in a GET_STATE that asks for the current offer. */
static bool discovery_request(struct vsr *v, struct vsr_fetch *request)
{
    *request = (struct vsr_fetch){
        .max_bytes =
            v->options.limits.command_bytes + v->options.limits.manifest_bytes,
        .max_entries = 1,
    };
    return vsr_protocol_nonce(v, &request->nonce);
}

static bool discovery_poll(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (t->target.active ||
        (t->round != ROUND_CATCHUP && t->round != ROUND_WARM &&
         t->round != ROUND_EPOCH) ||
        (!hard_safe(v) && !t->uninitialized_hint))
        return false;
    if (round_pauses(v) || (t->discovery_waiting && !expired(v, t->retry_at)))
        return false;
    /* The donor rotates only when the request can go out: a refused SEND has
     * not asked the next one anything. */
    if (!vsr_operation_available(v, VSR_OP_SEND, 0))
        return false;
    if (t->discovery_waiting && t->round == ROUND_WARM)
        t->discovery_peer = warm_peer(v);
    if (t->discovery_waiting && t->round == ROUND_EPOCH)
        t->discovery_peer = epoch_peer(v);
    struct vsr_fetch request;
    if (!discovery_request(v, &request))
        return true;
    if (!send_control(v, t->discovery_peer, VSR_MSG_GET_STATE, 0, &request,
                      NULL, 0))
        return false;
    t->discovery_nonce = request.nonce;
    t->discovery_waiting = true;
    t->retry_at = vsr_after(v, v->options.retry_ns);
    return true;
}

/* Whether the replica could now ask a member of its seed for the way to a later
 * epoch. An epoch older than the seed's is one that the group has left, and
 * everyone in it may have retired. While STARTING it would drop the answer, and
 * the runtime polls no RETIRED or FAILED replica. */
static bool asks_seed(const struct vsr *v)
{
    const struct vsr_membership *seed = v->options.seed;
    return v->status.epoch < seed->epoch &&
           (seed->count > 1 || seed->members[0].id != v->options.replica) &&
           v->status.state != VSR_STATE_STARTING && hard_safe(v) &&
           vsr_operation_available(v, VSR_OP_SEND, 0);
}

/* One question beside whatever else the replica does
 * (decisions/restarted-replica-asks-its-seed). A member of a later epoch answers
 * a GET_STATE with NEW_EPOCH, whoever sent it. The nonce is kept nowhere, so an
 * offer, which a member of this replica's own epoch answers with, matches
 * nothing. */
static bool seed_poll(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    const struct vsr_membership *seed = v->options.seed;
    if (!v->time_set || !asks_seed(v) ||
        (t->seed_at != VSR_NO_DEADLINE && !expired(v, t->seed_at)))
        return false;
    uint32_t index = t->seed_cursor % seed->count;
    if (seed->members[index].id == v->options.replica)
        index = (index + 1) % seed->count;
    struct vsr_fetch request;
    if (!discovery_request(v, &request))
        return true;
    if (!send_control(v, seed->members[index].id, VSR_MSG_GET_STATE, 0,
                      &request, NULL, 0))
        return false;
    t->seed_cursor = index + 1;
    t->seed_at = vsr_after(v, v->options.retry_ns);
    return true;
}

/* A learner that neither transfers, discovers nor restores. */
static bool warm_idle(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    return v->status.state == VSR_STATE_WARMING && t->round == ROUND_NONE &&
           !t->target.active && !t->boot_restore;
}

/* Only a STEADY epoch can end, and only a learner outside it can settle. */
static bool can_settle(const struct vsr *v)
{
    return transition_const(v)->recovery_owed != VSR_OWED_NONE && learner(v) &&
           vsr_protocol_const(v)->epoch.phase == VSR_EPOCH_STEADY;
}

/* Warm-up is continuous: an idle learner periodically rediscovers the
 * membership it knows and catches up to the latest committed position, or
 * is redirected to a later epoch, so the transfer at admission stays small.
 * One discovery per heartbeat, never while a transfer, an epoch handoff, or
 * a hard-state transaction is in progress. A learner that owes a recovery takes
 * turns: a round that settles it, then a discovery. */
static bool warm_poll(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    const bool idle = warm_idle(v);
    if ((!idle && !settling(v)) || !v->time_set)
        return false;
    if (t->warm_at == VSR_NO_DEADLINE) {
        t->warm_at = vsr_after(v, v->options.heartbeat_ns);
        return false;
    }
    if (!expired(v, t->warm_at) || !hard_safe(v))
        return false;
    if (idle && can_settle(v))
        begin_settling(v);
    else
        begin_discovery(v, v->status.primary, true);
    return true;
}

/* The round's retry timer counts while its poll would resend: the hard state
 * lets the round talk, nothing is selected yet, and, for a discovery, whose
 * retry is one SEND, a request is out or the round pauses, and another could be
 * issued. */
static bool round_retries(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    if (t->target.active)
        return false;
    switch (t->round) {
    case ROUND_VIEW:
        return hard_safe(v) && !vsr_protocol_aside(v);
    case ROUND_RECOVERY:
        return hard_safe(v);
    case ROUND_SETTLE:
        return settling(v) && hard_safe(v);
    case ROUND_CATCHUP:
    case ROUND_WARM:
    case ROUND_EPOCH:
        return (t->discovery_waiting || t->pausing) &&
               (hard_safe(v) || t->uninitialized_hint) &&
               vsr_operation_available(v, VSR_OP_SEND, 0);
    default:
        return false;
    }
}

/* A catch-up, and a transfer after a view change, elect at any time; a view
 * round that has selected nothing elects once its hard state is safe. A view
 * round's timer is armed only once a quorum has called (view_poll). No timer
 * elects while the member waits for its disk: one that expired meanwhile acts
 * once the wait ends (decisions/stuck-disk-stands-aside). */
static bool round_elects(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    if (vsr_protocol_aside(v))
        return false;
    if (t->target.active &&
        (t->target.goal == TARGET_PRIMARY || t->target.goal == TARGET_BACKUP))
        return true;
    return t->round == ROUND_CATCHUP ||
           (t->round == ROUND_VIEW && !t->target.active && hard_safe(v));
}

/* A NORMAL backup that stops hearing its primary starts the next view, unless
 * it waits for its disk. */
static bool backup_elects(const struct vsr *v)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return v->status.state == VSR_STATE_NORMAL && !vsr_protocol_aside(v) &&
           !transition_const(v)->target.active && p->self != VSR_INDEX_NONE &&
           v->status.primary != v->options.replica;
}

static bool start_view_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (!vsr_protocol_ready(v))
        return false;
    if (t->ack_pending) {
        if (!send_control(v, v->status.primary, VSR_MSG_PREPARE_OK,
                          p->stable_end - 1, NULL, NULL, 0))
            return false;
        t->ack_pending = false;
        return true;
    }
    /* A primary that waits for its disk falls silent
     * (decisions/stuck-disk-stands-aside). */
    if (!t->start_pending || vsr_protocol_aside(v))
        return false;
    uint32_t offer = offer_current(v);
    if (offer == VSR_INDEX_NONE)
        return false;
    for (uint32_t i = 0; i < p->current.count; i++) {
        if (i == p->self || t->peers[i].start_sent)
            continue;
        const struct retained_offer *state = &t->offers[offer];
        if (!send_offer(v, p->current.members[i].id, VSR_MSG_START_VIEW,
                        state->state.log_end - 1, &state->state, &state->lease,
                        1, offer))
            return false;
        t->peers[i].start_sent = true;
        return true;
    }
    t->start_pending = false;
    return false;
}

static bool boot_restore_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (!t->boot_restore)
        return false;
    if (!t->boot_snapshot_started) {
        int result = vsr_checkpoint_adopt(v, NULL, VSR_INDEX_NONE,
                                          v->options.replica, v->status.role);
        if (result != VSR_OK)
            return false;
        t->boot_snapshot_started = true;
        return true;
    }
    if (vsr_checkpoint_busy(v) || p->application_busy || p->results_pending)
        return false;
    if (vsr_checkpoint_adoption_status(v) != VSR_OK)
        return false;
    /* A start that went on with a full log would eat what the host keeps for a
     * checkpoint, and after enough of them none would fit. */
    if (!replayed(v) || vsr_checkpoint_relief(v))
        return false;
    /* A durable restart preserves an uncommitted suffix. Its final entry can
     * fence all later proposals even though committed replay never loads it.
     * Inspect that tail before any normal request or read-fence NOOP can run. */
    if (p->log_end > p->stable_commit + 1 &&
        vsr_protocol_log_find(v, p->log_end - 1) == NULL)
        return vsr_protocol_load_log(v, p->log_end - 1, p->log_end);
    t->boot_restore = false;
    t->warmed = true;
    end_replay(v);
    if (t->restore_state == VSR_HARD_NORMAL)
        vsr_protocol_normal(v);
    else if (t->restore_state == VSR_HARD_VIEW_CHANGE)
        enter_view(v, v->status.view);
    else if (t->restore_state == VSR_HARD_TRANSITIONING) {
        v->status.state = VSR_STATE_TRANSITIONING;
        vsr_changed(v);
    }
    return true;
}

bool vsr_transition_poll(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (!t->enabled && !vsr_protocol_ready(v))
        return false;
    t->enabled = true;
    /* Protocol input can precede the first TIME. Arm previously untimed
     * intents when the host supplies its clock, including already sent fetches. */
    if (v->time_set) {
        if (t->round != ROUND_NONE && t->retry_at == VSR_NO_DEADLINE)
            t->retry_at =
                t->pausing ? vsr_after(v, v->options.retry_ns) : v->now;
        /* A view round without a target arms its own once called. */
        if ((t->round == ROUND_CATCHUP ||
             (t->round == ROUND_VIEW && t->target.active)) &&
            t->election_at == VSR_NO_DEADLINE)
            t->election_at = vsr_after(v, v->options.view_timeout_ns);
        if (t->target.active && t->target.retry_at == VSR_NO_DEADLINE)
            t->target.retry_at = v->now;
        for (uint32_t i = 0; i < v->options.limits.transfers; i++)
            if (t->offers[i].used && t->offers[i].expires == VSR_NO_DEADLINE)
                t->offers[i].expires =
                    vsr_after(v, v->options.transfer_timeout_ns);
    }
    if (t->redirect_pending && hard_safe(v) &&
        p->epoch.boundary <= p->stable_commit &&
        send_control(v, t->redirect_peer, VSR_MSG_NEW_EPOCH, p->epoch.boundary,
                     &p->epoch, NULL, 0)) {
        t->redirect_pending = false;
        return true;
    }
    /* Drop idle offers before trying to allocate replacements. Active indexed
     * reads and selected local histories keep independent references. */
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        if (t->offers[i].used && t->offers[i].references == 0 &&
            expired(v, t->offers[i].expires)) {
            release_offer(v, i);
            return true;
        }
    }
    if (boot_restore_poll(v) || target_poll(v))
        return true;
    if ((expired(v, t->election_at) && round_elects(v)) ||
        (expired(v, p->election_at) && backup_elects(v)))
        return next_view(v);
    return view_poll(v) || warm_poll(v) || recovery_poll(v) ||
           discovery_poll(v) || start_view_poll(v) ||
           recover_response_poll(v) || server_poll(v) || seed_poll(v);
}

/* A discovery reply that is not a chunk for a selected transfer: an offer
 * from the peer this replica asked, in the view it is entering. That is the
 * view the sender is NORMAL in or, in an epoch round, was last NORMAL in, and
 * such a round enters it only once it has the whole history. */
static void receive_discovery(struct vsr *v, const struct vsr_message *message,
                              const struct vsr_state_chunk *chunk,
                              uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    const bool epoch = t->round == ROUND_EPOCH;
    const uint64_t view = epoch ? chunk->state.last_normal_view : message->view;
    if (!t->target.active && t->discovery_waiting &&
        message->from == t->discovery_peer &&
        message->type == VSR_MSG_NEW_STATE && chunk->first == 0 &&
        chunk->next == 0 && chunk->state.entries.count == 0 &&
        vsr_nonce_equal(chunk->nonce, t->discovery_nonce) &&
        (t->uninitialized_hint
             ? vsr_membership_equal(&p->current, chunk->state.epoch->current)
             : compatible_offer(v, &chunk->state)) &&
        offer_reaches(v, &chunk->state) &&
        chunk->state.committed >= t->committed_floor &&
        chunk->state.view == message->view &&
        VSR_VIEW_RESTART(chunk->state.last_normal_view) ==
            VSR_VIEW_RESTART(message->view) &&
        chunk->state.last_normal_view == view) {
        if (view < v->status.view)
            return;
        if (t->uninitialized_hint) {
            bool recover = t->recovery_owed != VSR_OWED_NONE;
            vsr_protocol_configuration(v, chunk->state.epoch);
            p->epoch.phase = VSR_EPOCH_TRANSFERRING;
            t->uninitialized_hint = false;
            p->identity_pending = true;
            p->hard_dirty = true;
            v->status.view = message->view;
            p->last_normal_view = 0;
            /* A replica absent from the discovered membership cannot
             * recover from it; it resumes warm-up as a learner. With f = 0
             * the recovery never completes. The discovered offer can't stand
             * in for it: this replica may lead the offered view, and the donor
             * may lack an entry that it proposed there. */
            if (recover && p->self != VSR_INDEX_NONE) {
                begin_recovery(v);
                vsr_epochs_discovered(v);
                return;
            }
        }
        if (!epoch) {
            v->status.view = view;
            v->status.primary = vsr_primary(&p->current, view);
            if (message->from != v->status.primary && t->round != ROUND_WARM)
                return;
        }
        consider_offer(v, message->from, &chunk->state, lease, VSR_INDEX_NONE);
        /* A learner rebuilds once per incarnation; later warm-ups only
         * extend the state it already materialized. */
        select_best(v,
                    epoch                    ? TARGET_EPOCH
                    : t->round == ROUND_WARM ? TARGET_WARM
                                             : TARGET_CATCHUP,
                    epoch || (t->round == ROUND_WARM && !t->warmed));
        t->discovery_waiting = false;
        renew_election(v);
        if (t->round != ROUND_WARM)
            p->hard_dirty = true;
    }
}

/* Every response counted in a round is from the highest view told. That may be
 * below the stored view, which this replica may have called alone, but not below
 * its last normal view, which was established. A learner calls no view, so the
 * one it has was established too. It takes only an offer that brings what it
 * knows to be committed, as a discovery does. */
static void receive_recovery_response(struct vsr *v,
                                      const struct vsr_message *message,
                                      uint32_t sender, uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    const struct vsr_recovery *response = message->body;
    const bool settles = settling(v);
    if ((t->round != ROUND_RECOVERY && !settles) || t->target.active ||
        !vsr_nonce_equal(response->nonce, t->recovery_nonce) ||
        message->view < t->highest_view ||
        message->view < (settles ? v->status.view : p->last_normal_view))
        return;
    uint64_t primary = vsr_primary(&p->current, message->view);
    if ((message->from == primary) != (response->state != NULL))
        return;
    if (response->state != NULL &&
        (!compatible_offer(v, response->state) ||
         response->state->view != message->view ||
         response->state->last_normal_view != message->view ||
         (foreign_view(v, message->view) && response->state->partial != 0) ||
         (settles && response->state->committed < t->committed_floor)))
        return;
    if (message->view > t->highest_view) {
        bool restart = message->view > v->status.view;
        for (uint32_t i = 0; i < p->current.count; i++)
            restart |= t->peers[i].recovered;
        t->highest_view = message->view;
        if (message->view > v->status.view) {
            v->status.view = message->view;
            v->status.primary = primary;
        }
        if (restart) {
            if (settles)
                begin_settling(v);
            else
                begin_recovery(v);
            return;
        }
    }
    t->peers[sender].recovered = true;
    t->peers[sender].stored = message->number;
    /* An offer left out keeps the round open, and the next one of the same
     * history can bring the checkpoint. */
    if (response->state != NULL && offer_reaches(v, response->state))
        consider_offer(v, message->from, response->state, lease,
                       VSR_INDEX_NONE);
}

static void receive_start_view_change(struct vsr *v,
                                      const struct vsr_message *message,
                                      uint32_t sender)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (v->status.state == VSR_STATE_RECOVERING ||
        v->status.state == VSR_STATE_WARMING ||
        p->epoch.phase == VSR_EPOCH_TRANSFERRING)
        return;
    /* A call for its own view leaves a catch-up alone: that view has a primary
     * already, and if it is gone the catch-up's election timer runs out. */
    if (message->view > v->status.view)
        enter_view(v, message->view);
    if (t->round != ROUND_VIEW || t->target.active)
        return;
    const struct vsr_nonce *call = message->body;
    struct round_peer *peer = &t->peers[sender];
    /* Which of two runs of a member is the later is unknown, so the last one
     * heard from counts. A live run repeats its call until it wins. */
    if (!peer->svc || !vsr_id_equal(peer->call.incarnation, call->incarnation))
        t->voting = false;
    if (message->from == v->status.primary &&
        (!peer->svc || !vsr_nonce_equal(peer->call, *call)))
        t->dvc_sent = false;
    peer->svc = true;
    peer->call = *call;
}

/* A vote proves something only in the round it was cast for, so one that does
 * not count changes nothing, the committed floor included. */
static void receive_do_view_change(struct vsr *v,
                                   const struct vsr_message *message,
                                   uint32_t sender, uint32_t lease)
{
    struct vsr_transition *t = transition(v);
    const struct vsr_recovery *vote = message->body;
    const struct vsr_log_state *state = vote->state;
    struct round_peer *peer = &t->peers[sender];
    if (t->round != ROUND_VIEW || t->target.active || !t->voting ||
        message->view != v->status.view || state->view != message->view ||
        !compatible_offer(v, state) ||
        !vsr_nonce_equal(vote->nonce, t->view_nonce) ||
        !vsr_id_equal(state->revision.incarnation, peer->call.incarnation))
        return;
    peer->dvc = true;
    consider_offer(v, message->from, state, lease, VSR_INDEX_NONE);
}

static void receive_start_view(struct vsr *v, const struct vsr_message *message,
                               uint32_t lease)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    const struct vsr_log_state *state = message->body;
    if (t->round == ROUND_RECOVERY ||
        p->epoch.phase == VSR_EPOCH_TRANSFERRING ||
        !compatible_offer(v, state) || state->view != message->view ||
        state->last_normal_view != message->view)
        return;
    if (message->view == v->status.view && vsr_protocol_ready(v) &&
        state->log_end <= p->stable_end &&
        state->committed <= p->stable_commit) {
        t->ack_pending = true;
        return;
    }
    /* The view has committed more since its primary made this offer: a COMMIT
     * overtook it. A NORMAL replica acknowledges what it holds; any other goes
     * on with the round that will bring it the rest. */
    raise_floor(v);
    if (message->view == v->status.view &&
        state->log_end <= t->committed_floor) {
        if (v->status.state == VSR_STATE_NORMAL)
            t->ack_pending = true;
        return;
    }
    if (message->view > v->status.view)
        enter_view(v, message->view);
    if (t->target.active)
        return;
    if (t->round != ROUND_VIEW)
        enter_view(v, message->view);
    consider_offer(v, message->from, state, lease, VSR_INDEX_NONE);
    select_best(v, TARGET_BACKUP, false);
    renew_election(v);
}

/* A PREPARE or COMMIT this replica cannot follow in place: a later view, a
 * gap in its log, or a state that is not NORMAL starts a catch-up. One that
 * is consumed during a transfer still shows its view's primary alive, the
 * only sender the caller lets through. That counts while the replica works
 * on what it has; with a request out only the answer counts, so a primary
 * that does not serve is replaced. True means the message was consumed here. */
static bool receive_normal_gap(struct vsr *v, const struct vsr_message *message)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (message->view == v->status.view && !t->discovery_waiting &&
        !t->target.waiting)
        renew_election(v);
    if (t->round == ROUND_RECOVERY || t->target.active ||
        v->status.state == VSR_STATE_WARMING ||
        p->epoch.phase == VSR_EPOCH_TRANSFERRING) {
        return true;
    }
    bool gap =
        message->type == VSR_MSG_COMMIT
            ? message->number >= p->log_end
            : ((const struct vsr_prepare *)message->body)->batch.entries[0].op >
                  p->log_end;
    /* Entries this replica dropped for lack of room are no gap while the
     * primary still sends them again. */
    gap = gap && !vsr_protocol_cut(v);
    if (message->view > v->status.view || gap ||
        v->status.state != VSR_STATE_NORMAL) {
        bool new_round =
            t->round != ROUND_CATCHUP || message->view > v->status.view;
        v->status.view = message->view;
        v->status.primary = message->from;
        if (new_round)
            begin_discovery(v, message->from, false);
        uint64_t known =
            message->type == VSR_MSG_COMMIT
                ? message->number
                : ((const struct vsr_prepare *)message->body)->committed;
        if (known > t->committed_floor)
            t->committed_floor = known;
        return true;
    }
    return false;
}

void vsr_transition_redirect(struct vsr *v, uint64_t peer)
{
    struct vsr_transition *t = transition(v);
    /* A seed past epoch 0 is no descriptor that could be told. */
    if (vsr_protocol(v)->epoch.previous == NULL)
        return;
    t->redirect_peer = peer;
    t->redirect_pending = true;
    t->enabled = true;
}

/* Peer references to a later number end local voting before we process any
 * other part of the message. An epoch discovery may use either membership
 * or the seed, which may be the only surviving address of a learner. */
static bool restart_peer(const struct vsr *v, uint64_t peer)
{
    const struct vsr_protocol *p = vsr_protocol_const(v);
    return peer != v->options.replica &&
           (vsr_member_index(&p->current, peer) != VSR_INDEX_NONE ||
            (p->epoch.previous != NULL &&
             vsr_member_index(p->epoch.previous, peer) != VSR_INDEX_NONE) ||
            vsr_member_index(v->options.seed, peer) != VSR_INDEX_NONE);
}

bool vsr_transition_publishing_history(const struct vsr *v)
{
    const struct selected_target *target = &transition_const(v)->target;
    return target->active && target->foreign && target->phase == TARGET_NORMAL;
}

void vsr_transition_observe_restart(struct vsr *v,
                                    const struct vsr_message *message)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (!restart_peer(v, message->from) ||
        v->status.state == VSR_STATE_RETIRED || vsr_epochs_waiting(v) ||
        vsr_epochs_publishing_history(v) ||
        vsr_transition_publishing_history(v))
        return;
    if (VSR_VIEW_RESTART(message->view) <= VSR_VIEW_RESTART(v->status.view))
        return;
    v->status.view = message->view;
    v->status.primary = vsr_primary(&p->current, message->view);
    t->committed_floor = 0;
    t->highest_view = 0;
    t->boot_restore = false;
    t->rebuilt = false;
    p->replay = false;
    p->replay_through = 0;
    t->installed_foreign = false;
    vsr_epochs_restart_changed(v);
    if (learner(v)) {
        /* The response that revealed the number may already be the answer to
         * this exact discovery. Let its existing nonce match. */
        if (t->round != ROUND_WARM || t->target.active)
            begin_discovery(v, message->from, true);
        p->hard_dirty = !t->uninitialized_hint;
    } else if (p->epoch.phase == VSR_EPOCH_TRANSFERRING &&
               v->status.state == VSR_STATE_TRANSITIONING) {
        (void)vsr_transition_epoch(v, message->from, p->epoch.boundary);
    } else {
        begin_recovery(v);
    }
    vsr_changed(v);
}

int vsr_transition_event(struct vsr *v, const struct vsr_event *event,
                         uint32_t lease, bool *handled)
{
    *handled = false;
    if (event->type != VSR_EVENT_MESSAGE)
        return VSR_OK;
    const struct vsr_message *message = event->data;
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    if (!vsr_id_equal(message->cluster, v->options.cluster)) {
        *handled = true;
        return VSR_OK;
    }
    const uint32_t known = VSR_VIEW_RESTART(v->status.view);
    const uint32_t told = VSR_VIEW_RESTART(message->view);
    bool asks = message->type == VSR_MSG_GET_STATE ||
                message->type == VSR_MSG_GET_LOG ||
                message->type == VSR_MSG_RECOVERY;
    bool older_epoch = message->epoch < v->status.epoch;
    if ((told < known && !asks) || (told > known && older_epoch)) {
        *handled = true;
        return VSR_OK;
    }
    if (message->epoch != v->status.epoch) {
        /* Announcements can be lost after handoff finishes. A surviving seed
         * member remains a discovery route for an older authenticated peer. */
        if (message->epoch < v->status.epoch && p->epoch.previous != NULL &&
            message->from != v->options.replica &&
            (message->type == VSR_MSG_GET_STATE ||
             message->type == VSR_MSG_GET_LOG ||
             vsr_member_index(&p->current, message->from) != VSR_INDEX_NONE ||
             vsr_member_index(p->epoch.previous, message->from) !=
                 VSR_INDEX_NONE))
            vsr_transition_redirect(v, message->from);
        *handled = true;
        return VSR_OK;
    }
    if (told > known) {
        vsr_transition_observe_restart(v, message);
        if (told != VSR_VIEW_RESTART(v->status.view)) {
            *handled = true;
            return VSR_OK;
        }
    }
    /* Retention advertisements are scoped by epoch and restart, not by view
     * count. A member
     * recovering or changing views still needs the promises that TRIM and the
     * publication of an advertised remote anchor count; dropping them below
     * keeps a wiped witness waiting forever. */
    if (message->type == VSR_MSG_CHECKPOINT)
        return VSR_OK;
    if (message->type == VSR_MSG_GET_STATE ||
        message->type == VSR_MSG_GET_LOG) {
        *handled = true;
        return t->enabled || vsr_protocol_ready(v) ||
                       (v->status.state == VSR_STATE_TRANSITIONING &&
                        hard_safe(v))
                   ? receive_fetch(v, message)
                   : VSR_OK;
    }
    uint32_t sender = vsr_member_index(&p->current, message->from);
    if (message->type == VSR_MSG_NEW_STATE || message->type == VSR_MSG_LOG ||
        message->type == VSR_MSG_STATE_UNAVAILABLE) {
        *handled = true;
        const struct vsr_state_chunk *chunk = message->body;
        if (!receive_chunk(v, message, chunk, lease))
            receive_discovery(v, message, chunk, lease);
        return VSR_OK;
    }
    /* An authenticated replica that the epoch doesn't name is a learner that
     * settles what it owes. One slot suffices: it asks again until it has. */
    if (message->type == VSR_MSG_RECOVERY && sender == VSR_INDEX_NONE) {
        *handled = true;
        if (vsr_protocol_ready(v)) {
            t->learner_nonce =
                ((const struct vsr_recovery *)message->body)->nonce;
            t->learner_peer = message->from;
        }
        return VSR_OK;
    }
    if (sender == VSR_INDEX_NONE || message->from == v->options.replica) {
        *handled = true;
        return VSR_OK;
    }
    if (message->type == VSR_MSG_RECOVERY) {
        *handled = true;
        if (told == known)
            vsr_checkpoint_ask(v, message->from);
        if (vsr_protocol_ready(v)) {
            t->peers[sender].reply_nonce =
                ((const struct vsr_recovery *)message->body)->nonce;
            t->peers[sender].reply_pending = true;
        }
        return VSR_OK;
    }
    if (message->type == VSR_MSG_RECOVERY_RESPONSE) {
        *handled = true;
        receive_recovery_response(v, message, sender, lease);
        return VSR_OK;
    }
    bool primary_message = message->type == VSR_MSG_PREPARE ||
                           message->type == VSR_MSG_COMMIT ||
                           message->type == VSR_MSG_START_VIEW ||
                           message->type == VSR_MSG_READ_PROBE;
    if (primary_message &&
        message->from != vsr_primary(&p->current, message->view)) {
        *handled = true;
        return VSR_OK;
    }
    if (message->view < v->status.view) {
        *handled = true;
        return VSR_OK;
    }
    if (message->type == VSR_MSG_START_VIEW_CHANGE) {
        *handled = true;
        receive_start_view_change(v, message, sender);
        return VSR_OK;
    }
    if (message->type == VSR_MSG_DO_VIEW_CHANGE) {
        *handled = true;
        receive_do_view_change(v, message, sender, lease);
        return VSR_OK;
    }
    if (message->type == VSR_MSG_START_VIEW) {
        *handled = true;
        receive_start_view(v, message, lease);
        return VSR_OK;
    }
    if ((message->type == VSR_MSG_PREPARE || message->type == VSR_MSG_COMMIT) &&
        receive_normal_gap(v, message)) {
        *handled = true;
        return VSR_OK;
    }
    if (message->view > v->status.view)
        *handled = true;
    return VSR_OK;
}

void vsr_transition_complete(struct vsr *v, struct vsr_operation *operation,
                             const struct vsr_event *event, uint32_t lease)
{
    struct vsr_transition *t = transition(v);
    uint32_t tag = (uint32_t)operation->tag;
    if (tag == TAG_CONTROL)
        return;
    if (tag == TAG_OFFER_SEND) {
        uint32_t index = (uint32_t)(operation->tag >> 32);
        if (index < v->options.limits.transfers)
            offer_unreference(v, index);
        return;
    }
    if (tag == TAG_SERVE_LOAD) {
        uint32_t index = (uint32_t)(operation->tag >> 32);
        if (index >= v->options.limits.transfers)
            return;
        struct state_server *server = &t->servers[index];
        if (server->phase != SERVER_LOADING ||
            server->load_id != operation->output.id)
            return;
        if (event->status == VSR_IO_RETRY) {
            server->phase = SERVER_LOAD;
            server->retry_at = vsr_after(v, v->options.retry_ns);
        } else if (event->status != VSR_IO_OK) {
            vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
        } else {
            /* A failed retain has failed the engine; nothing is served. */
            if (!vsr_lease_retain(v, lease))
                return;
            server->lease = lease;
            server->loaded = event->data;
            server->phase = SERVER_REPLY;
        }
        return;
    }
    struct selected_target *target = &t->target;
    if (!target->active)
        return;
    if (tag == TAG_TARGET_LOAD && target->load_id == operation->output.id) {
        target->load_id = 0;
        if (event->status == VSR_IO_RETRY)
            return;
        if (event->status != VSR_IO_OK) {
            vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
            return;
        }
        const struct vsr_loaded *loaded = event->data;
        if (loaded->count == 0 || loaded->next > target->state.log_end) {
            vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
            return;
        }
        take_chunk(v, loaded->items, loaded->count, lease);
    } else if (tag == TAG_ANCHOR_LOAD &&
               target->anchor_id == operation->output.id) {
        target->anchor_id = 0;
        if (event->status == VSR_IO_RETRY)
            return;
        /* Absence means the prefix is not retained readably: replace it. */
        if (event->status == VSR_IO_NOT_FOUND) {
            if (target->phase == TARGET_PREFIX)
                target->prefix_hi = target->prefix_lo;
            else
                target->anchor = ANCHOR_MISSING;
            return;
        }
        if (event->status != VSR_IO_OK) {
            vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
            return;
        }
        const struct vsr_loaded *loaded = event->data;
        const struct vsr_entry *entries = loaded->items;
        if (target->phase == TARGET_PREFIX) {
            if (loaded->count != 1)
                vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
            else {
                target->probe_op = entries[0].op;
                target->probe_epoch = entries[0].epoch;
                target->probe_view = entries[0].view;
                /* A LOAD from an indexed revision can outlive the log cache.
                 * Keep its name, not a pointer into the completion. */
                target->prefix_probe_ready = true;
            }
            return;
        }
        target->anchor =
            loaded->count == 1 &&
                    anchor_retained(&entries[0], target->state.checkpoint)
                ? ANCHOR_RETAINED
                : ANCHOR_MISSING;
    } else if (tag == TAG_COMPARE_LOAD &&
               target->compare_id == operation->output.id) {
        target->compare_id = 0;
        if (event->status == VSR_IO_RETRY)
            return;
        if (event->status != VSR_IO_OK) {
            vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
            return;
        }
        const struct vsr_loaded *loaded = event->data;
        const struct vsr_entry *entries = loaded->items;
        uint32_t offset = target->append_offset;
        if (loaded->count == 0 ||
            loaded->count > target->entry_count - offset) {
            vsr_fail(v, VSR_FAILURE_STORAGE, operation, event->status);
            return;
        }
        for (uint32_t i = 0; i < loaded->count; i++) {
            if (!vsr_entry_equal(&entries[i], &target->entries[offset + i])) {
                if (entries[i].op <= vsr_protocol(v)->stable_commit) {
                    vsr_fail(v, VSR_FAILURE_INVARIANT, operation,
                             event->status);
                    return;
                }
                target->append_offset = offset + i;
                target->phase = TARGET_APPEND;
                return;
            }
        }
        /* A load bounded by the payload budget may cover only part of the
         * overlap; the comparison resumes past the verified prefix. */
        target->append_offset = offset + loaded->count;
    }
}

static void earliest(uint64_t *result, uint64_t at, bool counts)
{
    if (at < *result && counts)
        *result = at;
}

/* The timers the poll would act on if they expired now, under the conditions
 * it checks itself (docs/design/decisions/deadline-means-work.md). */
uint64_t vsr_transition_deadline(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    uint64_t result = VSR_NO_DEADLINE;
    if (!t->enabled)
        return result;
    earliest(&result, t->retry_at, round_retries(v));
    earliest(&result, t->election_at, round_elects(v));
    earliest(&result, vsr_protocol_const(v)->election_at, backup_elects(v));
    earliest(&result, t->target.retry_at,
             t->target.active && t->target.waiting &&
                 vsr_operation_available(v, VSR_OP_SEND, 0));
    earliest(&result, t->target.room_at, target_gives_up(v));
    earliest(&result, t->warm_at,
             (warm_idle(v) || settling(v)) && hard_safe(v));
    earliest(&result, t->seed_at, asks_seed(v));
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        const struct retained_offer *offer = &t->offers[i];
        const struct state_server *server = &t->servers[i];
        earliest(&result, offer->expires,
                 offer->used && offer->references == 0);
        if (server->phase == SERVER_LOAD) {
            uint64_t bytes = server_load_bytes(v, server);
            earliest(&result, server->retry_at,
                     bytes != 0 &&
                         vsr_operation_available(v, VSR_OP_LOAD, bytes));
        }
    }
    return result;
}

void vsr_transition_stop(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    reset_round(v);
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        vsr_lease_release(v, t->servers[i].lease);
        t->servers[i].lease = VSR_INDEX_NONE;
        if (t->servers[i].phase != SERVER_FREE)
            offer_unreference(v, t->servers[i].offer);
        t->servers[i].phase = SERVER_FREE;
        release_offer(v, i);
    }
    t->enabled = false;
}

bool vsr_transition_boot_loaded(struct vsr *v,
                                const struct vsr_recovered *recovered,
                                uint32_t lease)
{
    struct vsr_transition *t = transition(v);
    struct vsr_protocol *p = vsr_protocol(v);
    t->enabled = true;
    const bool foreign = foreign_view(v, v->status.view);
    if (recovered->checkpoint != NULL) {
        if (!vsr_checkpoint_recover(v, recovered->checkpoint, lease,
                                    v->status.role, !foreign)) {
            vsr_fail(v, VSR_FAILURE_INVARIANT, NULL, VSR_IO_OK);
            return true;
        }
        t->boot_snapshot_started = !foreign;
    }
    if (recovered->hard.state == VSR_HARD_RETIRED) {
        v->status.state = VSR_STATE_RETIRED;
        p->replay = false;
        vsr_changed(v);
        return true;
    }
    t->recovery_owed = recovered->hard.recovery_owed;
    if (t->recovery_owed == VSR_OWED_NONE &&
        v->options.durability == VSR_REPLICATED)
        t->recovery_owed = VSR_OWED_RESTART;
    /* A learner belongs to neither group of its persisted configuration.
     * Quorum recovery is for members; a learner resumes the nonvoting
     * warm-up its hard state records, in the role it recorded. In a STEADY
     * epoch it rediscovers the group; an unfinished epoch installation
     * restores like a member's and the handoff resumes. Its RECOVERING record
     * is that of any WARMING learner and says nothing of a debt. */
    if (foreign) {
        if (p->epoch.phase == VSR_EPOCH_TRANSFERRING &&
            recovered->hard.state != VSR_HARD_RECOVERING) {
            v->status.state = VSR_STATE_TRANSITIONING;
            p->replay = false;
        } else if (learner(v)) {
            begin_discovery(v, v->status.primary, true);
        } else {
            begin_recovery(v);
        }
        return true;
    }
    if (learner(v)) {
        if (p->epoch.phase == VSR_EPOCH_STEADY) {
            begin_discovery(v, v->status.primary, true);
            return true;
        }
        t->restore_state = VSR_HARD_TRANSITIONING;
        t->boot_restore = true;
        p->replay = true;
        return true;
    }
    if (v->options.durability == VSR_REPLICATED ||
        recovered->hard.state == VSR_HARD_RECOVERING) {
        begin_recovery(v);
        return true;
    }
    t->restore_state = recovered->hard.state;
    t->boot_restore = recovered->hard.state != VSR_HARD_RETIRED;
    p->replay = t->boot_restore;
    return true;
}

bool vsr_transition_boot_missing(struct vsr *v)
{
    struct vsr_protocol *p = vsr_protocol(v);
    struct vsr_transition *t = transition(v);
    /* JOIN states that this replica never voted. RECOVER states nothing, and
     * the seed proves nothing: a later group may have admitted the replica. */
    t->recovery_owed = v->options.start_mode == VSR_START_RECOVER
                           ? VSR_OWED_STORE
                           : VSR_OWED_NONE;
    p->identity_pending = true;
    p->hard_dirty = true;
    if (v->options.seed->epoch != 0) {
        begin_discovery(v, v->status.primary, true);
        t->uninitialized_hint = true;
        p->identity_pending = false;
        p->hard_dirty = false;
    } else if (v->options.start_mode == VSR_START_JOIN ||
               p->self == VSR_INDEX_NONE) {
        /* Nothing to restore and no group to recover from: a replica absent
         * from its seed can only warm up from scratch as a learner. */
        begin_discovery(v, v->status.primary, true);
    } else {
        begin_recovery(v);
    }
    return true;
}

bool vsr_transition_apply_allowed(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    if (t->target.active)
        return t->target.phase >= TARGET_REPLAY || target_starves(v);
    if (t->boot_restore)
        return t->boot_snapshot_started && !vsr_checkpoint_busy(v);
    return !foreign_view(v, v->status.view) || t->installed_foreign;
}

bool vsr_transition_notifies(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    return !foreign_view(v, v->status.view) || t->installed_foreign ||
           (t->target.active && t->target.foreign &&
            (t->target.phase >= TARGET_REPLAY || target_starves(v)));
}

bool vsr_transition_capture_allowed(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    /* Inside a handoff a replay is over before it has applied all that it may,
     * and the checkpoint is to cover that. */
    const bool done = replayed(v) && !replays(v);
    if (t->target.active)
        return t->target.phase == TARGET_REPLAY
                   ? done
                   : target_starves(v) && !target_replays(v);
    if ((t->boot_restore && !t->boot_snapshot_started) ||
        foreign_view(v, v->status.view))
        return false;
    return v->status.state == VSR_STATE_NORMAL || done;
}

uint64_t vsr_transition_min_sequence(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    uint64_t minimum = vsr_protocol_const(v)->safe_sequence;
    for (uint32_t i = 0; i < v->options.limits.transfers; i++) {
        if (t->offers[i].used && t->offers[i].state.revision.sequence < minimum)
            minimum = t->offers[i].state.revision.sequence;
    }
    if (t->target.active && t->target.source == v->options.replica &&
        t->target.state.revision.sequence < minimum)
        minimum = t->target.state.revision.sequence;
    return minimum;
}

bool vsr_transition_epoch_fence(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    struct vsr_protocol *p = vsr_protocol(v);
    if (t->uninitialized_hint && p->next_sequence == 1 &&
        v->status.stored_sequence == 0) {
        t->uninitialized_hint = false;
        return true;
    }
    if (t->epoch_fence_sequence != 0) {
        return p->safe_sequence >= t->epoch_fence_sequence;
    }
    v->status.state = VSR_STATE_RECOVERING;
    if (p->safe_sequence + 1 != p->next_sequence || p->application_busy ||
        p->results_pending)
        return false;
    struct vsr_hard_state hard;
    vsr_protocol_hard(v, &hard);
    hard.committed = p->stable_commit;
    struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    if (!vsr_protocol_store(v, &change, 1, NULL, 0, p->written_end,
                            p->stable_commit, 0, &t->epoch_fence_sequence))
        return false;
    p->hard_sequence = t->epoch_fence_sequence;
    p->hard_dirty = false;
    return false;
}

bool vsr_transition_epoch(struct vsr *v, uint64_t peer, uint64_t boundary)
{
    struct vsr_transition *t = transition(v);
    reset_round(v);
    t->enabled = true;
    t->round = ROUND_EPOCH;
    /* The caller crossed the old-epoch fence. A later handoff must establish
     * its own fence rather than reuse this completed transaction forever. */
    t->epoch_fence_sequence = 0;
    t->epoch_boundary = boundary;
    /* What an earlier donor said is committed no longer counts: it may be gone,
     * and the one left may know less. */
    t->committed_floor = boundary;
    raise_floor(v);
    t->discovery_peer = peer;
    t->retry_at = v->time_set ? v->now : VSR_NO_DEADLINE;
    t->election_at = VSR_NO_DEADLINE;
    vsr_protocol(v)->hard_dirty = true;
    if (vsr_protocol(v)->next_sequence == 1 && v->status.stored_sequence == 0)
        vsr_protocol(v)->identity_pending = true;
    vsr_protocol(v)->replay = false;
    v->status.state = VSR_STATE_TRANSITIONING;
    return true;
}

bool vsr_transition_installing(const struct vsr *v)
{
    const struct vsr_transition *t = transition_const(v);
    return t->target.active || t->boot_restore;
}

bool vsr_transition_busy(const struct vsr *v)
{
    return vsr_transition_installing(v) ||
           transition_const(v)->round != ROUND_NONE;
}

bool vsr_transition_storing(const struct vsr *v)
{
    const struct selected_target *target = &transition_const(v)->target;
    return target->active &&
           (target->phase == TARGET_COMPARE || target->phase == TARGET_APPEND ||
            target->compare_id != 0);
}

bool vsr_transition_starves(const struct vsr *v)
{
    return target_starves(v);
}

uint32_t vsr_transition_recovery_owed(const struct vsr *v)
{
    return transition_const(v)->recovery_owed;
}

/* A later view or a new round ends the NORMAL record by resetting the target. A
 * later epoch's descriptor does too: vsr_protocol_normal won't enter NORMAL. The
 * record also ends a quorum recovery: once it is safe nothing is owed, and a
 * restart from it needs no other. */
void vsr_transition_issued(const struct vsr *v, struct vsr_hard_state *hard)
{
    const struct selected_target *target = &transition_const(v)->target;
    if (!target->active || target->phase != TARGET_NORMAL)
        return;
    if (!vsr_epochs_waiting(v) && target->goal != TARGET_WARM)
        hard->state = VSR_HARD_NORMAL;
    if (target->goal == TARGET_RECOVERY)
        hard->recovery_owed = VSR_OWED_NONE;
}

bool vsr_transition_epoch_history(const struct vsr *v,
                                  struct vsr_hard_state *hard)
{
    const struct vsr_transition *t = transition_const(v);
    if (!t->installed_foreign)
        return false;
    if (hard != NULL) {
        hard->last_normal_view = hard->view;
        hard->survived = t->installed_survived;
        hard->origin = t->installed_origin;
        hard->partial = 0;
    }
    return true;
}

void vsr_transition_epoch_history_safe(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    if (!t->installed_foreign)
        return;
    struct vsr_protocol *p = vsr_protocol(v);
    p->last_normal_view = v->status.view;
    p->survived = t->installed_survived;
    p->origin = t->installed_origin;
    p->partial = 0;
    t->installed_foreign = false;
    vsr_protocol_history_installed(v);
}

void vsr_transition_epoch_entered(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    /* The committed boundary closes the old epoch. A view change or
     * catch-up still running for it has nothing left to select: its offers,
     * votes, and pending acknowledgments describe old-epoch views and must
     * not carry into the new epoch, which starts at the first view of its
     * restart number. The committed floor survives the boundary. */
    reset_round(v);
    t->round = ROUND_NONE;
    t->rebuilt = false;
    t->highest_view = 0;
    t->retry_at = VSR_NO_DEADLINE;
    t->election_at = VSR_NO_DEADLINE;
    /* The fence that preceded this entry, if any, is consumed: a later
     * handoff must establish its own rather than reuse a completed one. */
    t->epoch_fence_sequence = 0;
    t->installed_foreign = false;
    if (foreign_view(v, v->status.view))
        t->committed_floor = 0;
}

bool vsr_transition_epoch_recover(struct vsr *v)
{
    struct vsr_transition *t = transition(v);
    struct vsr_protocol *p = vsr_protocol(v);
    /* Membership knowledge never establishes voting readiness. A replica
     * that owes a quorum recovery, and would vote in the learned epoch,
     * restarts that recovery there: responses now come from NORMAL members
     * of the learned membership, its quorum applies, and the highest-view
     * primary's complete history replaces whatever one donor could offer.
     * Every further epoch learned meanwhile restarts it the same way. The
     * single-donor transfer stays reserved for a replica whose own state is
     * authoritative through its committed prefix and that cast no vote in
     * the learned epoch: an old-epoch member learning the boundary, an
     * unfinished durable installation, or a learner that owes nothing. A
     * learner that restarted without its state may have voted in this epoch
     * before, so it owes one too. A replica that the learned epoch doesn't
     * name can't vote there: a removed member only needs the history through
     * the boundary in order to retire, and a learner only follows. Either
     * still owes what it owed.
     *
     * With f = 0 the quorum of n responses from n - 1 peers can never form,
     * and every quorum of the learned epoch is its whole membership: any
     * other member took part in every decision this replica could have
     * voted in, so the single-donor transfer from one such member brings
     * everything that was committed. It can lack what this replica proposed
     * as a primary and nobody decided (open/faultless-primary-reuses-op). The
     * transfer pays nothing for a later epoch with f > 0, in which this
     * replica may have voted too. */
    if (t->recovery_owed == VSR_OWED_NONE || p->self == VSR_INDEX_NONE ||
        p->current.faults == 0)
        return false;
    t->epoch_boundary = p->epoch.boundary;
    if (p->next_sequence == 1 && v->status.stored_sequence == 0)
        p->identity_pending = true;
    /* The boundary can be learned from the log that a durable restart still
     * replays, or the restart can find this epoch entered. The recovery
     * replaces what that restore would have reached. */
    t->boot_restore = false;
    p->replay = false;
    begin_recovery(v);
    if (t->committed_floor < p->epoch.boundary)
        t->committed_floor = p->epoch.boundary;
    return true;
}

void vsr_transition_hard(struct vsr *v, struct vsr_hard_state *hard)
{
    /* A known later boundary is explicit nonvoting metadata until its history
     * arrives. Never downgrade the persisted epoch to make local bounds fit.
     * A quorum recovery in progress keeps its RECOVERING record, which the
     * validator accepts with such a boundary, so a durable restart resumes
     * the recovery rather than an installation it never qualified for. */
    if (hard->state == VSR_HARD_RECOVERING &&
        v->status.state == VSR_STATE_RECOVERING)
        return;
    if (hard->epoch->boundary > hard->committed &&
        hard->epoch->phase == VSR_EPOCH_TRANSFERRING)
        hard->state = VSR_HARD_TRANSITIONING;
}
