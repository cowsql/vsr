#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* A member installs an epoch from a donor that is changing view.
 *
 * Origin: `tests/fuzzy/cluster 420 1 600 quiet 160`. The members that installed
 * an epoch can start a view change before enough others have. It needs the call
 * of one that is still TRANSFERRING, and that one used to refuse their history,
 * since a donor in VIEW_CHANGE offers a last normal view below its view. So each
 * side waited for the other. Now it takes the whole history of any donor and
 * stands in the donor's last normal view
 * (decisions/handoff-takes-any-donors-history).
 *
 * Three full members and f = 1. Member LATE misses everything while the other
 * two commit the RECONFIGURE, which keeps the members, and more entries. Then
 * one of the two crashes, and the other calls the next view before LATE has
 * heard of the epoch:
 *
 * - the donor was last NORMAL in view 0, or in view 1 and changes to view 2;
 * - LATE crashes at every point of the transfer and starts again from its store;
 *   the old epoch can be STEADY or still INSTALLED when the fence is stored;
 * - a first donor, which knows more to be committed, crashes at every point of
 *   the transfer, and the second one is changing view;
 * - a promoted witness that already holds the boundary can't fetch the first
 *   donor's checkpoint.
 *
 * With f = 0 a member that lost its state uses the same transfer, and takes
 * nothing less than the donor's whole log.
 *
 * A catch-up, a warm-up and a quorum recovery still take nothing from a sender
 * that isn't NORMAL: each gets an answer that says so, and then the true one. */

enum { NODES = 4, LATE = 3, LEARNER = 4, BOUNDARY = 3, WHOLE = 11 };

/* What the late member had when it first was NORMAL in the target epoch. */
struct arrival {
    bool seen;
    uint64_t view;
    uint64_t committed;
    uint64_t log_end;
};

struct world {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES + 1];
    bool cut[NODES + 1][NODES + 1];
    uint32_t held;      /* Messages of this type stay queued; 0 for none. */
    bool mute_promises; /* Drop incoming promises so LATE stays INSTALLED. */
    uint64_t now;
    uint64_t epoch;    /* The group's. */
    uint64_t steps;    /* Completions at, and deliveries to, the late member. */
    uint64_t crash_at; /* The step after which the victim crashes, or 0. */
    uint64_t victim;   /* Or 0: the late member and member 2 are cut off. */
    bool
        reboot; /* The late member crashes once its store has entered epoch 1. */
    uint64_t stored;  /* The late member's revisions up to here were watched. */
    uint64_t fetches; /* Range fetches sent by the late member or learner. */
    uint64_t
        fence_sequence; /* The late member restarted on this fence, or 0. */
    struct vsr_nonce fence_probe[NODES + 1];
    struct arrival arrival;
};

static struct vsr_status status(const struct world *w, uint64_t id)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(w->nodes[id]), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool alive(const struct world *w, uint64_t id)
{
    return w->nodes[id] != NULL && mem_node_alive(w->nodes[id]);
}

static const struct vsr_recovered *stored(const struct world *w, uint64_t id)
{
    struct mem_store *store = mem_node_store(w->nodes[id]);
    return mem_store_recovered(store, mem_store_readable(store));
}

/* Until the late member is NORMAL in the target epoch, each hard state it
 * stores for that epoch with less than the whole history names only view 0. */
static void watch(struct world *w)
{
    struct mem_store *store = mem_node_store(w->nodes[LATE]);
    for (; w->stored < mem_store_readable(store); w->stored++) {
        const struct vsr_recovered *revision =
            mem_store_recovered(store, w->stored + 1);
        CHECK(revision != NULL);
        if (w->fence_sequence != 0 && revision->sequence > w->fence_sequence)
            CHECK(revision->hard.epoch->current->epoch == w->epoch);
        if (w->epoch == 0 || w->arrival.seen ||
            revision->hard.epoch->current->epoch != w->epoch ||
            revision->log_end >= WHOLE)
            continue;
        CHECK(revision->hard.view == 0);
        CHECK(revision->hard.last_normal_view == 0);
    }
    const struct vsr_status late = status(w, LATE);
    if (w->epoch == 0 || w->arrival.seen || late.epoch != w->epoch ||
        late.state != VSR_STATE_NORMAL)
        return;
    w->arrival = (struct arrival){true, late.view, late.committed,
                                  stored(w, LATE)->log_end};
}

static void crash(struct world *w, uint64_t id)
{
    mem_node_crash(w->nodes[id]);
    w->crash_at = 0;
}

/* Cuts or joins two members, both ways. */
static void link(struct world *w, uint64_t a, uint64_t b, bool up)
{
    w->cut[a][b] = w->cut[b][a] = !up;
}

static void stepped(struct world *w, uint64_t id)
{
    if (id != LATE)
        return;
    watch(w);
    if (w->reboot) {
        struct mem_store *store = mem_node_store(w->nodes[LATE]);
        const struct vsr_recovered *durable =
            mem_store_recovered(store, mem_store_durable(store));
        if (durable != NULL && durable->hard.epoch->current->epoch == 1) {
            w->reboot = false;
            crash(w, LATE);
            return;
        }
    }
    if (++w->steps != w->crash_at)
        return;
    if (w->victim != 0)
        crash(w, w->victim);
    else
        link(w, 2, LATE, false);
}

static bool step_messages(struct world *w)
{
    for (size_t i = 0; i < mem_cluster_messages(w->cluster); i++) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(w->cluster, i, &to);
        if (w->fence_sequence != 0 && message->from == LATE &&
            message->epoch < w->epoch) {
            CHECK(message->type == VSR_MSG_GET_STATE);
            const struct vsr_fetch *probe = message->body;
            CHECK(probe->revision.sequence == 0);
            CHECK(to == 1 || to == 2);
            w->fence_probe[to] = probe->nonce;
        }
        if (w->cut[message->from][to] || !alive(w, to) ||
            (to == LATE && w->fence_sequence != 0 &&
             message->type == VSR_MSG_START_EPOCH) ||
            (to == LATE && w->mute_promises &&
             message->type == VSR_MSG_EPOCH_STARTED)) {
            mem_cluster_drop(w->cluster, i);
            return true;
        }
        if (w->held != 0 && message->type == w->held)
            continue;
        const bool fetch = message->type == VSR_MSG_GET_STATE &&
                           message->from >= LATE &&
                           ((const struct vsr_fetch *)message->body)->first;
        if (!mem_cluster_deliver(w->cluster, i))
            continue;
        w->fetches += fetch;
        stepped(w, to);
        return true;
    }
    return false;
}

/* Runs the live members until nothing moves. */
static void drive(struct world *w)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint64_t id = 1; id <= NODES; id++) {
            if (!alive(w, id))
                continue;
            const struct mem_step step = mem_node_event(w->nodes[id], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(w->nodes[id]); j++) {
                if (mem_node_complete(w->nodes[id], j, VSR_IO_OK)) {
                    progress = true;
                    stepped(w, id);
                    break;
                }
            }
        }
        if (step_messages(w))
            progress = true;
        mem_cluster_check(w->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(struct world *w, uint64_t id)
{
    if (!alive(w, id))
        return;
    for (unsigned attempt = 0; attempt < 10000; attempt++)
        if (mem_node_time(w->nodes[id], w->now).consumed == 1)
            return;
    CHECK(false);
}

static void create(struct world *w, uint32_t durability, uint32_t late_role)
{
    const struct vsr_member members[] = {
        {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {LATE, late_role, 0}};
    const struct vsr_membership group = {0, members, 3, 1};
    *w = (struct world){.cluster = mem_cluster_create()};
    for (uint64_t id = 1; id <= LATE; id++) {
        struct vsr_options options = mem_options(id, &group);
        options.durability = durability;
        options.limits.batch_entries = 2;
        w->nodes[id] = mem_cluster_add(w->cluster, &options);
        tick(w, id);
    }
    drive(w);
}

static void submit(struct world *w, uint64_t to, uint64_t client, uint32_t type,
                   const void *body)
{
    const struct vsr_request request = {
        {{7, client}, 1}, status(w, to).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &request, 1};
    CHECK(mem_node_event(w->nodes[to], &event).consumed == 1);
}

/* The command that becomes op `op`, sent by a client of the same number. */
static void command(struct world *w, uint64_t to, uint64_t op)
{
    const struct vsr_span span = {"donor", 5};
    const struct vsr_blob body = {&span, 5, 1, 0};
    submit(w, to, op, VSR_REQUEST_COMMAND, &body);
}

/* Members 1 and 2 commit commands up to the boundary, commit the RECONFIGURE
 * there, and install the new epoch. */
static void reconfigure(struct world *w, uint64_t boundary)
{
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {w->epoch + 1, members, 3, 1};
    for (uint64_t op = status(w, 1).committed + 1; op < boundary; op++)
        command(w, 1, op);
    drive(w);
    submit(w, 1, boundary, VSR_REQUEST_RECONFIGURE, &next);
    w->epoch = next.epoch;
    drive(w);
    for (uint64_t id = 1; id <= 2; id++) {
        CHECK(status(w, id).epoch == w->epoch);
        CHECK(status(w, id).committed == boundary);
        CHECK(status(w, id).state == VSR_STATE_NORMAL);
    }
}

/* The member hears nobody for a view timeout and calls the next view. */
static void time_out(struct world *w, uint64_t id)
{
    w->now += 60;
    tick(w, id);
    drive(w);
}

static bool converged(const struct world *w)
{
    uint64_t view = UINT64_MAX;
    for (uint64_t id = 1; id <= LATE; id++) {
        if (!alive(w, id))
            continue;
        const struct vsr_status current = status(w, id);
        if (view == UINT64_MAX)
            view = current.view;
        if (current.state != VSR_STATE_NORMAL || current.epoch != w->epoch ||
            current.configuration->phase != VSR_EPOCH_STEADY ||
            current.view != view)
            return false;
    }
    return true;
}

static void settle(struct world *w)
{
    for (unsigned round = 0; round < 400; round++) {
        drive(w);
        if (converged(w))
            return;
        w->now += 5;
        for (uint64_t id = 1; id <= NODES; id++)
            tick(w, id);
    }
    CHECK(false);
}

/* The late member is in the group: nothing that was committed is lost, and the
 * group commits one command more. */
static void finish(struct world *w, uint64_t committed)
{
    settle(w);
    const uint64_t primary = status(w, LATE).primary;
    CHECK(alive(w, primary));
    CHECK(status(w, LATE).role == VSR_MEMBER_FULL);
    command(w, primary, 100);
    settle(w);
    const uint64_t last = status(w, primary).committed;
    CHECK(last > committed);
    for (unsigned round = 0; status(w, LATE).applied < last; round++) {
        CHECK(round < 100);
        w->now += 5;
        for (uint64_t id = 1; id <= LATE; id++)
            tick(w, id);
        drive(w);
    }
    for (uint64_t op = 1; op <= committed; op++) {
        const struct vsr_entry *entry = mem_node_history(w->nodes[LATE], op);
        CHECK(entry != NULL && entry->request.client.lo == op);
    }
    mem_cluster_destroy(w->cluster);
}

/* One member of 1 and 2 commits ops through WHOLE - 2 in `view`, proposes one
 * more, which reaches the other, and crashes. The other, the donor, then calls
 * the next view. LATE still knows only the old epoch. Returns the donor. */
static uint64_t strand(struct world *w, uint32_t durability, uint64_t view,
                       bool unfinished)
{
    create(w, durability, VSR_MEMBER_FULL);
    if (unfinished) {
        w->mute_promises = true;
        reconfigure(w, 1);
        CHECK(status(w, 1).configuration->phase == VSR_EPOCH_STEADY);
        CHECK(status(w, 2).configuration->phase == VSR_EPOCH_STEADY);
        CHECK(status(w, LATE).state == VSR_STATE_NORMAL);
        CHECK(status(w, LATE).configuration->phase == VSR_EPOCH_INSTALLED);
        w->mute_promises = false;
        w->arrival = (struct arrival){0};
    }
    link(w, 1, LATE, false);
    link(w, 2, LATE, false);
    reconfigure(w, BOUNDARY);
    const uint64_t dead = view + 1, donor = 3 - dead;
    if (view != 0)
        time_out(w, dead);
    CHECK(status(w, dead).primary == dead && status(w, donor).view == view);
    for (uint64_t op = BOUNDARY + 1; op < WHOLE - 1; op++) {
        command(w, dead, op);
        drive(w);
    }
    w->now += 10;
    tick(w, dead);
    drive(w);
    CHECK(status(w, donor).committed == WHOLE - 2);
    w->cut[donor][dead] = true;
    command(w, dead, WHOLE - 1);
    drive(w);
    CHECK(status(w, dead).committed == WHOLE - 2);
    crash(w, dead);
    time_out(w, donor);
    CHECK(status(w, donor).state == VSR_STATE_VIEW_CHANGE);
    CHECK(status(w, donor).view == view + 1);
    CHECK(stored(w, donor)->log_end == WHOLE);
    CHECK(stored(w, donor)->hard.last_normal_view == view);
    CHECK(status(w, LATE).epoch + 1 == w->epoch);
    link(w, donor, LATE, true);
    return donor;
}

static void install_from_view_change(uint32_t durability, uint64_t view)
{
    struct world w;
    (void)strand(&w, durability, view, false);
    finish(&w, WHOLE - 2);
    CHECK(w.arrival.seen && w.arrival.view == view);
    CHECK(w.arrival.log_end == WHOLE);
    CHECK(w.arrival.committed == WHOLE - 2);
}

static void check_fenced(const struct world *w)
{
    const struct vsr_status late = status(w, LATE);
    CHECK(late.epoch + 1 == w->epoch && late.state == VSR_STATE_RECOVERING);
    CHECK(late.stored_sequence == w->fence_sequence);
    CHECK(late.view == stored(w, LATE)->hard.view);
}

static void inject_fenced(struct world *w, const struct vsr_message *message)
{
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, message, 1};
    const struct mem_step step = mem_node_event(w->nodes[LATE], &event);
    CHECK(step.result == VSR_OK && step.consumed == 1);
    check_fenced(w);
    drive(w);
    check_fenced(w);
}

/* Delay the survivor's redirect past an election timeout. Deliver old-epoch
 * traffic ourselves, where the link would otherwise drop it. */
static void hold_descriptor(struct world *w, uint64_t donor)
{
    drive(w);
    check_fenced(w);
    const uint64_t epoch = status(w, LATE).epoch;
    uint64_t view = status(w, LATE).view;
    if (view % LATE + 1 == LATE)
        view++;
    const uint64_t primary = view % LATE + 1;
    const struct vsr_log_state history = {
        .revision = {{primary, 1}, 1},
        .view = view,
        .last_normal_view = view,
        .committed = BOUNDARY - 1,
        .log_begin = 1,
        .log_end = BOUNDARY,
        .epoch = stored(w, LATE)->hard.epoch,
    };
    struct vsr_message message = {
        {1, 1}, epoch,        view,    primary, VSR_MSG_START_VIEW,
        0,      BOUNDARY - 1, &history};
    inject_fenced(w, &message);
    message.type = VSR_MSG_COMMIT;
    message.body = NULL;
    inject_fenced(w, &message);
    const struct vsr_nonce call = {{2, 1}, 1};
    message = (struct vsr_message){
        {1, 1}, epoch, view + 1, 2, VSR_MSG_START_VIEW_CHANGE, 0, 0, &call};
    inject_fenced(w, &message);
    for (unsigned round = 0; round < 12; round++) {
        w->now += 5;
        tick(w, LATE);
        drive(w);
        check_fenced(w);
    }
    CHECK(w->fence_probe[1].counter != 0 && w->fence_probe[2].counter != 0);
    /* A peer in this epoch could answer the probe with a matching offer. */
    const struct vsr_state_chunk offer = {.nonce = w->fence_probe[primary],
                                          .state = history};
    message = (struct vsr_message){
        {1, 1}, epoch,        view,  primary, VSR_MSG_NEW_STATE,
        0,      BOUNDARY - 1, &offer};
    inject_fenced(w, &message);
    w->cut[donor][LATE] = false;
}

/* LATE crashes after each step of its transfer in turn, including after the
 * old epoch's durable fence. What it has stored by then may be enough to
 * install in view 0, but never names the donor's view without the donor's log. */
static void crash_in_transfer(bool unfinished)
{
    uint64_t fenced = 0, resumed = 0, transferred = 0;
    for (uint64_t at = 1;; at++) {
        struct world w;
        const uint64_t donor = strand(&w, VSR_DURABLE, 1, unfinished);
        w.steps = 0;
        w.crash_at = at;
        w.victim = LATE;
        for (unsigned round = 0; alive(&w, LATE) && !w.arrival.seen; round++) {
            CHECK(round < 400);
            w.now += 5;
            for (uint64_t id = 1; id <= LATE; id++)
                tick(&w, id);
            drive(&w);
        }
        if (alive(&w, LATE)) {
            mem_cluster_destroy(w.cluster);
            break;
        }
        const bool before = !w.arrival.seen;
        const struct vsr_recovered *record = stored(&w, LATE);
        if (record->hard.state == VSR_HARD_RECOVERING) {
            CHECK(record->hard.epoch->current->epoch + 1 == w.epoch);
            CHECK(record->hard.epoch->phase ==
                  (unfinished ? VSR_EPOCH_INSTALLED : VSR_EPOCH_STEADY));
            CHECK(record->hard.recovery_owed == 0);
            /* Sends from the crashed incarnation aren't evidence about boot. */
            for (size_t i = mem_cluster_messages(w.cluster); i > 0; i--) {
                uint64_t to;
                if (mem_cluster_message(w.cluster, i - 1, &to)->from == LATE)
                    mem_cluster_drop(w.cluster, i - 1);
            }
            w.fence_sequence = record->sequence;
            w.cut[donor][LATE] = true;
            fenced++;
        }
        CHECK(mem_node_restart(w.nodes[LATE], (struct vsr_id){LATE, 2}) ==
              VSR_OK);
        w.stored = mem_store_readable(mem_node_store(w.nodes[LATE]));
        tick(&w, LATE);
        if (w.fence_sequence != 0)
            hold_descriptor(&w, donor);
        finish(&w, WHOLE - 2);
        CHECK(w.arrival.seen);
        if (!before)
            continue;
        CHECK(w.arrival.committed >= BOUNDARY);
        CHECK(w.arrival.view == 0 || w.arrival.view == 1);
        CHECK(w.arrival.view == 0 || w.arrival.log_end == WHOLE);
        if (w.arrival.log_end < WHOLE)
            resumed++;
        else
            transferred++;
    }
    CHECK(fenced != 0 && resumed != 0 && transferred != 0);
}

/* The first donor, member 1, is NORMAL and knows everything to be committed.
 * Member 2 has all of it and knows only the boundary, and is changing view.
 * The first donor crashes after each step of the transfer in turn. When LATE
 * restarted, it did so right after its store had entered the epoch. */
static void first_donor_dies(uint32_t durability, bool restarted)
{
    uint64_t own = 0, second = 0;
    for (uint64_t at = 1;; at++) {
        struct world w;
        create(&w, durability, VSR_MEMBER_FULL);
        link(&w, 1, LATE, false);
        link(&w, 2, LATE, false);
        reconfigure(&w, BOUNDARY);
        w.held = VSR_MSG_PREPARE_OK;
        for (uint64_t op = BOUNDARY + 1; op < WHOLE; op++)
            command(&w, 1, op);
        drive(&w);
        w.held = 0;
        w.cut[1][2] = true;
        drive(&w);
        CHECK(status(&w, 1).committed == WHOLE - 1);
        CHECK(stored(&w, 2)->log_end == WHOLE);
        CHECK(status(&w, 2).committed == BOUNDARY);
        w.cut[2][1] = true;
        time_out(&w, 2);
        CHECK(status(&w, 2).state == VSR_STATE_VIEW_CHANGE);

        link(&w, 1, LATE, true);
        w.reboot = restarted;
        for (unsigned round = 0; w.reboot; round++) {
            CHECK(round < 100);
            w.now += 5;
            tick(&w, 1);
            tick(&w, LATE);
            drive(&w);
        }
        if (restarted) {
            CHECK(mem_node_restart(w.nodes[LATE], (struct vsr_id){LATE, 2}) ==
                  VSR_OK);
            CHECK(stored(&w, LATE)->hard.committed < BOUNDARY);
            w.stored = mem_store_readable(mem_node_store(w.nodes[LATE]));
        }
        w.steps = 0;
        w.crash_at = at;
        w.victim = 1;
        for (unsigned round = 0; alive(&w, 1) && !w.arrival.seen; round++) {
            CHECK(round < 400);
            w.now += 5;
            tick(&w, 1);
            tick(&w, LATE);
            drive(&w);
        }
        const bool done = alive(&w, 1);
        if (done)
            crash(&w, 1);
        link(&w, 2, LATE, true);
        finish(&w, WHOLE - 1);
        CHECK(w.arrival.seen && w.arrival.view == 0);
        CHECK(w.arrival.committed >= BOUNDARY);
        if (done)
            break;
        if (w.arrival.log_end < WHOLE)
            own++;
        else if (w.arrival.committed == BOUNDARY)
            second++;
    }
    CHECK(own != 0 && second != 0);
}

/* Epoch 1 is {2, LATE} with f = 0. LATE votes there and loses its disk, so it
 * installs again from member 2, and needs everything that member has: a part of
 * it can lack what LATE voted for, even past the boundary. The two can't reach
 * each other for a while, from each step of the transfer in turn. */
static void lost_member_needs_whole_log(uint32_t durability)
{
    static const struct vsr_member members[] = {{2, VSR_MEMBER_FULL, 0},
                                                {LATE, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {1, members, 2, 0};
    uint64_t parts = 0;
    for (uint64_t at = 1;; at++) {
        struct world w;
        create(&w, durability, VSR_MEMBER_FULL);
        command(&w, 1, 1);
        command(&w, 1, 2);
        drive(&w);
        submit(&w, 1, BOUNDARY, VSR_REQUEST_RECONFIGURE, &next);
        w.epoch = next.epoch;
        drive(&w);
        for (uint64_t op = BOUNDARY + 1; op < WHOLE; op++) {
            command(&w, 2, op);
            drive(&w);
        }
        CHECK(status(&w, 2).committed == WHOLE - 1);
        mem_node_crash(w.nodes[LATE]);
        mem_node_lose_disk(w.nodes[LATE]);
        CHECK(mem_node_restart(w.nodes[LATE], (struct vsr_id){LATE, 2}) ==
              VSR_OK);
        w.arrival = (struct arrival){0};
        w.stored = w.steps = 0;
        w.crash_at = at;
        for (unsigned round = 0; !w.arrival.seen; round++) {
            CHECK(round < 100);
            if (round == 20) {
                const struct vsr_recovered *part = stored(&w, LATE);
                parts += part != NULL && part->hard.committed >= BOUNDARY;
                link(&w, 2, LATE, true);
            }
            w.now += 5;
            for (uint64_t id = 1; id <= LATE; id++)
                tick(&w, id);
            drive(&w);
        }
        CHECK(w.arrival.log_end == WHOLE);
        const bool done = w.steps < at;
        mem_cluster_destroy(w.cluster);
        if (done)
            break;
    }
    CHECK(parts != 0);
}

/* LATE is a witness of epoch 0 that follows the group, and the epoch makes it a
 * full member. It has the boundary before it asks anybody, but not the role, so
 * a first donor whose checkpoint it can't fetch isn't the last one it asks. */
static void promoted_witness_asks_again(uint32_t durability)
{
    struct world w;
    create(&w, durability, VSR_MEMBER_WITNESS);
    command(&w, 1, 1);
    drive(&w);
    for (uint64_t id = 1; id <= 2; id++) {
        const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
        CHECK(mem_node_event(w.nodes[id], &event).consumed == 1);
        drive(&w);
        CHECK(status(&w, id).checkpoint_op == 1);
    }
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {1, members, 3, 1};
    command(&w, 1, 2);
    submit(&w, 1, BOUNDARY, VSR_REQUEST_RECONFIGURE, &next);
    w.epoch = 1;
    unsigned refused = 0;
    for (size_t turn = 0; refused == 0; turn++) {
        CHECK(turn < 100000);
        for (uint64_t id = 1; id <= LATE; id++) {
            const struct mem_step step = mem_node_event(w.nodes[id], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            for (size_t j = 0; j < mem_node_effects(w.nodes[id]); j++) {
                const bool fetch =
                    id == LATE && mem_node_effect(w.nodes[id], j)->type ==
                                      VSR_OP_SNAPSHOT_FETCH;
                if (mem_node_complete(w.nodes[id], j,
                                      fetch ? VSR_IO_NOT_FOUND : VSR_IO_OK)) {
                    refused += fetch;
                    break;
                }
            }
        }
        (void)step_messages(&w);
    }
    CHECK(status(&w, LATE).epoch == 1);
    CHECK(status(&w, LATE).committed >= BOUNDARY);
    CHECK(status(&w, LATE).role == VSR_MEMBER_WITNESS);
    finish(&w, BOUNDARY);
    CHECK(w.arrival.seen);
}

/* Runs until an answer that carries an offer of view 1 waits for the member,
 * hands it a copy whose sender was last NORMAL in view 0, and then runs the
 * rest of that moment. The true answer is lost. */
static void answer_from_view_change(struct world *w, uint64_t to, uint32_t type)
{
    w->held = type;
    for (unsigned round = 0; round < 100; round++) {
        drive(w);
        for (size_t i = 0; i < mem_cluster_messages(w->cluster); i++) {
            uint64_t target;
            const struct vsr_message *message =
                mem_cluster_message(w->cluster, i, &target);
            if (target != to || message->type != type)
                continue;
            struct vsr_message altered = *message;
            struct vsr_state_chunk chunk;
            struct vsr_recovery recovery;
            struct vsr_log_state state;
            if (type == VSR_MSG_NEW_STATE) {
                chunk = *(const struct vsr_state_chunk *)message->body;
                CHECK(chunk.first == 0);
                CHECK(chunk.state.view == 1 && message->view == 1);
                CHECK(chunk.state.last_normal_view == 1);
                /* One that the group has moved past is refused anyway. */
                if (chunk.state.committed < status(w, 2).committed) {
                    mem_cluster_drop(w->cluster, i);
                    break;
                }
                chunk.state.last_normal_view = 0;
                altered.body = &chunk;
            } else {
                recovery = *(const struct vsr_recovery *)message->body;
                if (recovery.state == NULL)
                    continue;
                state = *recovery.state;
                CHECK(state.view == 1 && state.last_normal_view == 1);
                state.last_normal_view = 0;
                recovery.state = &state;
                altered.body = &recovery;
            }
            const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &altered,
                                            1};
            CHECK(mem_node_event(w->nodes[to], &event).consumed == 1);
            mem_cluster_drop(w->cluster, i);
            w->held = 0;
            return;
        }
        w->now += 5;
        for (uint64_t id = 1; id <= NODES; id++)
            tick(w, id);
    }
    CHECK(false);
}

/* Members 1 and 2 are NORMAL in view 1, which member 2 leads, and LATE, which
 * has missed some commits, is told that its sender isn't. */
static void others_need_normal(uint32_t round)
{
    struct world w;
    create(&w, VSR_DURABLE, VSR_MEMBER_FULL);
    link(&w, 1, 2, false);
    link(&w, 1, LATE, false);
    while (status(&w, 2).view == 0) {
        CHECK(w.now < 100);
        w.now += 5;
        for (uint64_t id = 1; id <= LATE; id++)
            tick(&w, id);
        drive(&w);
    }
    link(&w, 1, 2, true);
    link(&w, 1, LATE, true);
    settle(&w);
    CHECK(status(&w, LATE).view == 1 && status(&w, 2).primary == 2);
    uint64_t to = LATE;
    uint32_t type = VSR_MSG_NEW_STATE;
    if (round == VSR_STATE_WARMING) {
        const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                             {2, VSR_MEMBER_FULL, 0},
                                             {LATE, VSR_MEMBER_FULL, 0}};
        const struct vsr_membership group = {0, members, 3, 1};
        struct vsr_options options = mem_options(LEARNER, &group);
        options.limits.batch_entries = 2;
        options.start_mode = VSR_START_JOIN;
        options.join_role = VSR_MEMBER_FULL;
        w.nodes[LEARNER] = mem_cluster_add(w.cluster, &options);
        to = LEARNER;
    } else if (round == VSR_STATE_RECOVERING) {
        mem_node_crash(w.nodes[LATE]);
        mem_node_lose_disk(w.nodes[LATE]);
        CHECK(mem_node_restart(w.nodes[LATE], (struct vsr_id){LATE, 2}) ==
              VSR_OK);
        w.stored = 0;
        type = VSR_MSG_RECOVERY_RESPONSE;
    }
    link(&w, 2, to, false);
    command(&w, 2, 1);
    drive(&w);
    command(&w, 2, 2);
    drive(&w);
    link(&w, 2, to, true);
    w.fetches = 0;
    tick(&w, to);
    /* Its PREPARE leaves a gap behind at a backup that missed the two. */
    command(&w, 2, 3);
    answer_from_view_change(&w, to, type);
    drive(&w);
    CHECK(status(&w, to).state == round);
    CHECK(w.fetches == 0);
    for (unsigned turn = 0; status(&w, to).applied < 2; turn++) {
        CHECK(turn < 100);
        w.now += 5;
        for (uint64_t id = 1; id <= NODES; id++)
            tick(&w, id);
        drive(&w);
    }
    CHECK(w.fetches != 0);
    mem_cluster_destroy(w.cluster);
}

int main(int argc, char **argv)
{
    (void)argv;
    CHECK(argc == 1);
    static const uint32_t policies[] = {VSR_DURABLE, VSR_REPLICATED};
    for (size_t i = 0; i < 2; i++) {
        install_from_view_change(policies[i], 0);
        install_from_view_change(policies[i], 1);
        first_donor_dies(policies[i], false);
        promoted_witness_asks_again(policies[i]);
        lost_member_needs_whole_log(policies[i]);
    }
    first_donor_dies(VSR_DURABLE, true);
    crash_in_transfer(false);
    crash_in_transfer(true);
    others_need_normal(VSR_STATE_VIEW_CHANGE);
    others_need_normal(VSR_STATE_WARMING);
    others_need_normal(VSR_STATE_RECOVERING);
    return 0;
}
