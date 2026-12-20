#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdio.h>

/* Task 921: joining a later restart number, independently of the restart
 * round. Start three real cores on hand-built stores. Replica 2 leads restart
 * 1; replicas 1 and 3 have a longer, divergent committed tail in restart 0.
 * The common prefix is just op 1. Both old replicas must rebuild, discard the
 * old completed result, and let the same request execute at a new position.
 * Other schedules pin when the later primary's answer needs a quorum,
 * joining from a live view change, and screening all older-number traffic.
 * The remaining schedules cover a late witness, a restarted learner, an
 * epoch descriptor whose boundary conflicts with an older history, and an
 * undecided reconfiguration at the end of the later primary's log. A durable
 * RESTORE is also a crash cut for a witness, a learner and epoch joins. */

enum { OLD = 1, PRIMARY = 2, JOINING = 3, MEMBERS = 3, LEARNER = 4, TICK = 5 };

static const struct vsr_member members[] = {{OLD, VSR_MEMBER_FULL, 0},
                                            {PRIMARY, VSR_MEMBER_FULL, 0},
                                            {JOINING, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership group = {0, members, MEMBERS, 1};
static const struct vsr_membership next = {1, members, MEMBERS, 1};
static const struct vsr_member with_witness[] = {
    {OLD, VSR_MEMBER_FULL, 0},
    {PRIMARY, VSR_MEMBER_FULL, 0},
    {JOINING, VSR_MEMBER_WITNESS, 0}};
static const struct vsr_membership witness_group = {0, with_witness, MEMBERS,
                                                    1};
static const struct vsr_span spans[] = {{"old", 3}, {"new", 3}};
static const struct vsr_blob old_body = {&spans[0], 3, 1, 0};
static const struct vsr_blob new_body = {&spans[1], 3, 1, 0};
static const struct vsr_request_id lost = {{20, 1}, 1};
static const struct vsr_entry before[] = {
    {1, 0, 0, {{10, 1}, 1}, VSR_REQUEST_COMMAND, 0, &old_body},
    {2, 0, 0, {{20, 1}, 1}, VSR_REQUEST_COMMAND, 0, &old_body},
    {3, 0, 0, {{30, 1}, 1}, VSR_REQUEST_COMMAND, 0, &old_body},
};
static const struct vsr_entry after[] = {
    {1, 0, 0, {{10, 1}, 1}, VSR_REQUEST_COMMAND, 0, &old_body},
    {2, 0, VSR_VIEW_FIRST(1), {{40, 1}, 1}, VSR_REQUEST_COMMAND, 0, &new_body},
    {3, 0, VSR_VIEW_FIRST(1), {{50, 1}, 1}, VSR_REQUEST_RECONFIGURE, 0, &next},
};

enum watch {
    WATCH_NONE,
    WATCH_WITNESS,
    WATCH_LEARNER,
    WATCH_EPOCH,
    WATCH_QUORUM
};

struct restore_cut {
    struct mem_node *node;
    uint64_t restore;
    uint64_t recovered;
    uint64_t base;
    uint64_t epoch;
    uint32_t incarnation;
    uint32_t state;
    bool isolated;
    bool asked;
};

struct fixture {
    struct mem_cluster *cluster;
    struct mem_node *nodes[LEARNER + 1]; /* Indexed by replica ID. */
    uint64_t now;
    uint64_t boundary;
    enum watch watch;
    struct restore_cut crash;
    bool primary_answer;
    bool backup_answer;
    bool hold_epoch_started;
    bool new_epoch;
    bool drop_boundary_ack;
    bool dropped_boundary_ack;
    bool fenced;
    bool restored;
    bool installing;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(node), &s);
    if (s.failure.code != VSR_FAILURE_NONE)
        fprintf(stderr,
                "replica %" PRIu64 " failed: code=%" PRIu32 " view=%" PRIu64
                " restart=%" PRIu32 "\n",
                mem_node_id(node), s.failure.code, s.view, s.restart);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static const struct vsr_recovered *durable(struct mem_node *node)
{
    const struct mem_store *store = mem_node_store(node);
    return mem_store_recovered(store, mem_store_durable(store));
}

static void seed(struct fixture *f, const struct vsr_membership *membership,
                 uint64_t replica, uint32_t later_count, bool undecided,
                 const struct vsr_epoch *installed)
{
    const struct vsr_options options = mem_options(replica, membership);
    struct mem_node *node = mem_cluster_add(f->cluster, &options);
    f->nodes[replica] = node;
    mem_node_crash(node);
    const struct vsr_store_identity identity = {options.cluster, replica,
                                                VSR_DURABLE, 0};
    const struct vsr_epoch epoch = {membership, NULL, 0, VSR_EPOCH_STEADY, 0};
    struct vsr_hard_state hard = {.epoch = &epoch,
                                  .state = VSR_HARD_NORMAL,
                                  .role =
                                      membership->members[replica - 1].role};
    const struct vsr_change initial[] = {{VSR_STORE_IDENTITY, 1, 0, &identity},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    mem_node_seed_store(node, &(struct vsr_store){1, initial, 2, 0});

    const bool later = replica == PRIMARY;
    const uint32_t count = later ? later_count + (undecided ? 1u : 0u) : 3;
    if (later) {
        /* With two full members the first view names OLD; use the next
         * view in that number so PRIMARY still leads the fixture. */
        hard.view = hard.last_normal_view =
            VSR_VIEW_FIRST(1) + (membership == &witness_group ? 1u : 0u);
        hard.promised = VSR_VIEW_FIRST(1);
        hard.survived = 1;
    }
    hard.committed = later ? later_count : count;
    const struct vsr_entry *entries = later ? after : before;
    struct vsr_entry in_epoch[3];
    if (installed != NULL) {
        CHECK(!undecided && installed->boundary == 1);
        hard.epoch = installed;
        in_epoch[0] = (struct vsr_entry){
            1, 0, 0, {{10, 1}, 1}, VSR_REQUEST_RECONFIGURE, 0, &next};
        for (uint32_t i = 1; i < count; i++) {
            in_epoch[i] = entries[i];
            in_epoch[i].epoch = installed->current->epoch;
        }
        entries = in_epoch;
    }
    const struct vsr_change log[] = {
        {VSR_STORE_APPEND, count, 1, entries},
        {VSR_STORE_HARD_STATE, 1, 0, &hard},
    };
    mem_node_seed_store(node, &(struct vsr_store){2, log, 2, 0});
    CHECK(mem_node_restart(node, (struct vsr_id){replica, 2}) == VSR_OK);
    CHECK(mem_node_time(node, f->now).consumed == 1);
}

/* Sample progress at each step of the foreign epoch install, not only once
 * the handoff is STEADY. Its boundary number in the old log proves nothing. */
static void observe(struct fixture *f, struct mem_node *node)
{
    const uint64_t id = mem_node_id(node);
    const bool quorum = f->watch == WATCH_QUORUM && id == JOINING;
    const bool learner = f->watch == WATCH_LEARNER && id == LEARNER;
    const bool epoch = f->watch == WATCH_EPOCH && id == JOINING;
    const struct restore_cut *crash = &f->crash;
    const bool cutting = node == crash->node;
    if (!cutting && !quorum && !learner && !epoch)
        return;
    const struct vsr_status s = status(node);
    const bool reboot = cutting && crash->recovered != 0;
    if (cutting && !reboot) {
        CHECK(s.restart == 0 && s.survived == 0 && s.committed == 3);
        CHECK(s.applied == (s.role == VSR_MEMBER_WITNESS ? 0u : 3u));
    }
    if (reboot) {
        if (s.durable_sequence < crash->recovered) {
            CHECK(s.state == VSR_STATE_STARTING);
            return;
        }
        CHECK(s.epoch == crash->epoch);
        /* The crash resets the projection to the recovered base. A live
         * replay must not move either frontier in the old number. */
        if (s.restart == 0) {
            CHECK(s.state == crash->state);
            CHECK(s.committed == crash->base && s.applied == 0 &&
                  s.survived == 0);
        } else {
            CHECK(!crash->isolated && s.restart == 1 && s.survived == 1);
            CHECK(crash->restore > crash->recovered &&
                  s.durable_sequence > crash->restore);
        }
    }
    if (quorum && (s.restart == 1 || (VSR_VIEW_RESTART(s.view) == 1 &&
                                      s.state == VSR_STATE_NORMAL)))
        CHECK(f->backup_answer);
    if (!learner && !epoch)
        return;
    if (learner)
        CHECK(s.state == VSR_STATE_WARMING);
    const uint64_t end = learner ? 2 : f->boundary;
    const struct vsr_recovered *r = durable(node);
    CHECK(r != NULL);
    if (epoch && r->hard.epoch->current->epoch == 0 &&
        r->hard.state == VSR_HARD_RECOVERING) {
        CHECK(f->new_epoch && r->hard.committed == 3);
        CHECK(r->hard.last_normal_view == 0);
        f->fenced = true;
    }
    if (s.restart == 0) {
        if (!reboot)
            CHECK(s.applied == 3 && s.committed == 3 && s.survived == 0);
        if (epoch && s.epoch == 1) {
            CHECK(f->fenced && s.state != VSR_STATE_NORMAL);
            f->installing = true;
        }
    } else {
        CHECK(s.restart == 1 && s.survived == 1);
        CHECK(s.committed == end && s.applied == end);
        CHECK(r->hard.last_normal_view == VSR_VIEW_FIRST(1));
        CHECK(r->hard.committed == end && r->hard.partial == 0);
        if (epoch) {
            CHECK(f->fenced && f->installing && f->restored);
            CHECK(s.epoch == 1 && s.state == VSR_STATE_NORMAL);
            CHECK(r->hard.state == VSR_HARD_NORMAL &&
                  r->hard.epoch->phase != VSR_EPOCH_TRANSFERRING);
        }
    }
}

static bool complete(struct fixture *f, struct mem_node *node, size_t i)
{
    const struct vsr_op *op = mem_node_effect(node, i);
    const uint32_t type = op->type;
    const uint64_t id = mem_node_id(node);
    if (f->watch == WATCH_WITNESS && id == JOINING)
        CHECK(type != VSR_OP_APPLY && type != VSR_OP_SNAPSHOT_FETCH &&
              type != VSR_OP_SNAPSHOT_INSTALL);
    struct restore_cut *crash = &f->crash;
    const bool watched_epoch = f->watch == WATCH_EPOCH && id == JOINING;
    const bool cutting = node == crash->node;
    if (cutting && (type == VSR_OP_SNAPSHOT_INSTALL || type == VSR_OP_APPLY)) {
        CHECK(!crash->isolated && crash->recovered != 0);
        CHECK(crash->restore > crash->recovered &&
              status(node).durable_sequence >= crash->restore);
    }
    uint64_t restore = 0;
    if ((watched_epoch || cutting) && type == VSR_OP_STORE) {
        const struct vsr_store *store = op->data;
        for (uint32_t j = 0; j < store->count; j++) {
            const struct vsr_change *change = &store->changes[j];
            if (change->type == VSR_STORE_RESTORE_CHECKPOINT)
                restore = store->sequence;
            if (!watched_epoch || change->type != VSR_STORE_HARD_STATE)
                continue;
            const struct vsr_hard_state *h = change->data;
            if (h->epoch->current->epoch == 1) {
                CHECK(f->fenced && f->installing);
                if (h->epoch->phase == VSR_EPOCH_TRANSFERRING) {
                    CHECK(h->last_normal_view == 0);
                    CHECK(h->state != VSR_HARD_NORMAL);
                } else {
                    CHECK(f->restored && h->state == VSR_HARD_NORMAL);
                    CHECK(h->last_normal_view == VSR_VIEW_FIRST(1));
                    CHECK(mem_node_applied(node) == f->boundary);
                }
            }
        }
        if (restore != 0 && watched_epoch)
            CHECK(f->fenced && f->installing);
        if (restore != 0 && cutting)
            CHECK(!crash->isolated);
    }
    if (!mem_node_complete(node, i, VSR_IO_OK))
        return false;
    if (cutting && restore != 0)
        crash->restore = restore;
    f->restored |= watched_epoch && restore != 0;
    observe(f, node);
    return true;
}

static bool step_effects(struct fixture *f)
{
    bool progress = false;
    for (uint64_t i = 1; i <= LEARNER; i++) {
        struct mem_node *node = f->nodes[i];
        if (node == NULL || !mem_node_alive(node))
            continue;
        const struct mem_step step = mem_node_event(node, NULL);
        observe(f, node);
        progress |= step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
        for (size_t j = 0; j < mem_node_effects(node); j++) {
            if (complete(f, node, j)) {
                progress = true;
                break;
            }
        }
    }
    return progress;
}

static bool at_restore_cut(const struct fixture *f)
{
    const struct restore_cut *crash = &f->crash;
    return crash->restore != 0 && crash->recovered == 0 &&
           status(crash->node).durable_sequence >= crash->restore;
}

/* A cut drops messages in both directions. The store, effects and network
 * otherwise make fair progress, including at a cut-off replica. */
static void pump(struct fixture *f, uint32_t cut)
{
    for (uint32_t round = 0; round < 10000; round++) {
        bool progress = step_effects(f);
        if (at_restore_cut(f)) {
            mem_cluster_check(f->cluster);
            return; /* No application completion or message past the cut. */
        }
        for (size_t j = 0; j < mem_cluster_messages(f->cluster); j++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(f->cluster, j, &to);
            CHECK(to > 0 && to <= LEARNER && m->from > 0 && m->from <= LEARNER);
            if (m->from == LEARNER)
                CHECK(m->type == VSR_MSG_GET_STATE ||
                      m->type == VSR_MSG_GET_LOG ||
                      m->type == VSR_MSG_RECOVERY);
            if (f->crash.isolated && m->from == mem_node_id(f->crash.node)) {
                CHECK(m->type == VSR_MSG_GET_STATE ||
                      m->type == VSR_MSG_RECOVERY ||
                      m->type == VSR_MSG_START_EPOCH);
                struct vsr_id from = {0};
                if (f->crash.state == VSR_STATE_RECOVERING &&
                    m->type == VSR_MSG_RECOVERY)
                    from = ((const struct vsr_recovery *)m->body)
                               ->nonce.incarnation;
                else if (f->crash.state != VSR_STATE_RECOVERING &&
                         m->type == VSR_MSG_GET_STATE)
                    from =
                        ((const struct vsr_fetch *)m->body)->nonce.incarnation;
                f->crash.asked |=
                    from.hi == m->from && from.lo == f->crash.incarnation;
            }
            if (f->hold_epoch_started && to == PRIMARY &&
                m->type == VSR_MSG_EPOCH_STARTED)
                continue;
            const bool redirect = to == JOINING && m->from == PRIMARY &&
                                  m->type == VSR_MSG_NEW_EPOCH &&
                                  m->epoch == 1 &&
                                  VSR_VIEW_RESTART(m->view) == 1;
            const bool ack = f->drop_boundary_ack && to == PRIMARY &&
                             m->from == JOINING &&
                             m->type == VSR_MSG_PREPARE_OK && m->epoch == 0 &&
                             m->number == 3 && m->view == VSR_VIEW_FIRST(1);
            if ((cut & ((1u << to) | (1u << m->from))) != 0 ||
                f->nodes[to] == NULL || !mem_node_alive(f->nodes[to]) || ack ||
                (f->watch == WATCH_EPOCH && !f->new_epoch && to == JOINING &&
                 m->epoch == 1 && !redirect)) {
                f->dropped_boundary_ack |= ack;
                mem_cluster_drop(f->cluster, j);
            } else {
                const bool answer = to == JOINING &&
                                    m->type == VSR_MSG_RECOVERY_RESPONSE &&
                                    VSR_VIEW_RESTART(m->view) == 1;
                const bool primary =
                    answer && m->from == PRIMARY &&
                    ((const struct vsr_recovery *)m->body)->state != NULL;
                const bool backup =
                    answer && m->from == OLD &&
                    ((const struct vsr_recovery *)m->body)->state == NULL;
                if (!mem_cluster_deliver(f->cluster, j))
                    continue;
                f->primary_answer |= primary;
                f->backup_answer |= backup;
                f->new_epoch |= redirect;
                observe(f, f->nodes[to]);
            }
            progress = true;
            break;
        }
        mem_cluster_check(f->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void advance_time(struct fixture *f)
{
    f->now += TICK;
    for (uint64_t i = 1; i <= LEARNER; i++) {
        if (f->nodes[i] != NULL && mem_node_alive(f->nodes[i])) {
            CHECK(mem_node_time(f->nodes[i], f->now).consumed == 1);
            observe(f, f->nodes[i]);
        }
    }
}

static void tick(struct fixture *f, uint32_t cut)
{
    advance_time(f);
    pump(f, cut);
}

/* Keep exactly the durable RESTORE, then let the fresh incarnation run
 * without a donor. A checkpoint in the recovered store is staged, not an
 * instruction to install it locally. Only a fresh selection can use it. */
static void crash_at_restore(struct fixture *f, struct mem_node *node,
                             uint32_t incarnation, uint32_t state,
                             uint64_t epoch, uint32_t phase, uint64_t base,
                             uint32_t cut)
{
    struct restore_cut *crash = &f->crash;
    *crash = (struct restore_cut){.node = node,
                                  .base = base,
                                  .epoch = epoch,
                                  .incarnation = incarnation,
                                  .state = state};
    for (uint32_t k = 0; k < 100 && !at_restore_cut(f); k++)
        tick(f, cut);
    CHECK(at_restore_cut(f));
    const struct vsr_status before_crash = status(node);
    const struct vsr_recovered *r = durable(node);
    CHECK(r != NULL && r->sequence == crash->restore);
    CHECK(r->hard.epoch->current->epoch == epoch &&
          r->hard.epoch->phase == phase);
    CHECK(r->hard.state == (state == VSR_STATE_TRANSITIONING
                                ? VSR_HARD_TRANSITIONING
                                : VSR_HARD_RECOVERING));
    CHECK(r->hard.view == before_crash.view &&
          VSR_VIEW_RESTART(r->hard.view) == 1);
    CHECK(r->hard.last_normal_view == 0 && r->hard.committed == base);
    CHECK((base == 0 && r->checkpoint == NULL) ||
          (base != 0 && r->checkpoint != NULL && r->checkpoint->op == base));
    CHECK(r->log_begin == base + 1);
    CHECK(mem_node_applied(node) == before_crash.applied);

    crash->recovered = crash->restore;
    crash->isolated = true;
    f->restored = false;
    const uint64_t id = mem_node_id(node);
    mem_node_crash(node);
    CHECK(mem_node_restart(node, (struct vsr_id){id, incarnation}) == VSR_OK);
    CHECK(mem_node_time(node, f->now).consumed == 1);
    for (uint32_t k = 0; k < 5; k++)
        tick(f, cut | (1u << id));
    CHECK(crash->asked && crash->restore == crash->recovered);
    const struct vsr_status recovered = status(node);
    CHECK(recovered.restart == 0 && recovered.checkpoint_op == base);
    CHECK(recovered.durable_sequence >= crash->recovered);
    CHECK(mem_node_applied(node) == 0);
    crash->isolated = false;
}

/* Drain effects without delivering any network messages or advancing time. */
static void drain_effects(struct fixture *f)
{
    for (uint32_t round = 0; round < 10000; round++) {
        bool progress = step_effects(f);
        mem_cluster_check(f->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void inject(struct mem_node *node, const struct vsr_message *message)
{
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, message, 1};
    const struct mem_step step = mem_node_event(node, &event);
    CHECK(step.result == VSR_OK && step.consumed == 1);
}

static void request(struct mem_node *node, const struct vsr_request *r,
                    uint64_t route)
{
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, r, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

static const struct vsr_client_record *saved_result(struct mem_node *node)
{
    const struct mem_store *store = mem_node_store(node);
    return mem_store_client(store, mem_store_durable(store), lost.client);
}

static void check_entry(struct mem_node *node, const struct vsr_entry *expected)
{
    const struct vsr_entry *applied = mem_node_history(node, expected->op);
    CHECK(applied != NULL && mem_entry_equal(applied, expected));
}

static struct fixture start(const struct vsr_membership *membership,
                            uint32_t later_count, bool undecided)
{
    struct fixture f = {.cluster = mem_cluster_create()};
    for (uint64_t i = 1; i <= MEMBERS; i++)
        seed(&f, membership, i, later_count, undecided, NULL);
    pump(&f, UINT32_MAX);
    for (uint64_t i = 1; i <= MEMBERS; i++) {
        const struct vsr_status s = status(f.nodes[i]);
        const bool later = i == PRIMARY;
        CHECK(s.state == VSR_STATE_NORMAL && s.restart == (later ? 1u : 0u));
        CHECK(s.primary == (later ? PRIMARY : OLD));
        CHECK(s.committed == (later ? later_count : 3));
        if (s.role == VSR_MEMBER_WITNESS) {
            CHECK(s.applied == 0);
            continue;
        }
        CHECK(s.applied == s.committed);
        for (uint64_t op = 1; op <= s.applied; op++)
            check_entry(f.nodes[i], &(later ? after : before)[op - 1]);
        const struct vsr_client_record *result = saved_result(f.nodes[i]);
        if (later)
            CHECK(result == NULL);
        else
            CHECK(result != NULL && result->op == 2 &&
                  result->request.number == lost.number);
    }
    return f;
}

static bool joined(struct mem_node *node)
{
    const struct vsr_status s = status(node);
    return s.state == VSR_STATE_NORMAL && s.restart == 1;
}

static void check_after(struct mem_node *node, uint32_t state)
{
    const struct vsr_status s = status(node);
    CHECK(s.state == state && s.restart == 1 && s.survived == 1);
    CHECK(s.committed == 2 && s.applied == 2 && mem_node_applied(node) == 2);
    check_entry(node, &after[0]);
    check_entry(node, &after[1]);
    CHECK(mem_node_history(node, 3) == NULL);
    const struct vsr_recovered *saved = durable(node);
    CHECK(saved != NULL && saved->hard.state == (state == VSR_STATE_NORMAL
                                                     ? VSR_HARD_NORMAL
                                                     : VSR_HARD_RECOVERING));
    CHECK(VSR_VIEW_RESTART(saved->hard.last_normal_view) == 1);
    CHECK(saved->hard.committed == 2 && saved->log_end == 3);
    CHECK(saved->hard.survived == 1 && saved->hard.partial == 0);
    CHECK(saved_result(node) == NULL);
}

static void join_all(struct fixture *f)
{
    for (uint32_t k = 0;
         k < 100 && (!joined(f->nodes[OLD]) || !joined(f->nodes[JOINING])); k++)
        tick(f, 0);
    for (uint64_t i = 1; i <= MEMBERS; i++) {
        check_after(f->nodes[i], VSR_STATE_NORMAL);
        CHECK(mem_node_checksum(f->nodes[i]) ==
              mem_node_checksum(f->nodes[PRIMARY]));
    }
}

static void intact_store(void)
{
    struct fixture f = start(&group, 2, false);
    struct mem_node *joining = f.nodes[JOINING];
    const int32_t old_code = saved_result(joining)->result.code;

    /* No vote or answer reaches replica 3 from the other old member. */
    for (uint32_t k = 0; k < 100 && !joined(joining); k++)
        tick(&f, 1u << OLD);
    CHECK(joined(joining)); /* The later primary's answer alone suffices. */
    CHECK(f.primary_answer);
    check_after(joining, VSR_STATE_NORMAL);
    join_all(&f);

    /* Elect a replica that had actually stored the lost result, then retry
     * with the same request identity and body. A cached reply at op 2 or a
     * stale retained-request lookup at that position must not win. */
    mem_node_crash(f.nodes[PRIMARY]);
    for (uint32_t k = 0; k < 100 && status(joining).view <= VSR_VIEW_FIRST(1);
         k++)
        tick(&f, 0);
    for (uint32_t k = 0; k < 100 && !joined(joining); k++)
        tick(&f, 0);
    const struct vsr_status s = status(joining);
    CHECK(s.state == VSR_STATE_NORMAL && s.restart == 1 &&
          s.primary == JOINING);
    const struct vsr_request retry = {lost, 0, VSR_REQUEST_COMMAND, 0,
                                      &old_body};
    request(joining, &retry, 1);
    for (uint32_t k = 0; k < 100 && mem_node_replies(joining) == 0; k++)
        tick(&f, 0);
    CHECK(mem_node_replies(joining) == 1);
    uint64_t route;
    const struct vsr_reply *reply = mem_node_reply(joining, 0, &route);
    CHECK(route == 1 && reply->status == VSR_REPLY_OK &&
          reply->flags == VSR_REPLY_EXECUTED);
    CHECK(reply->op == 3 && reply->view == s.view &&
          reply->result.code != old_code);
    const struct vsr_entry executed = {
        3, 0, s.view, lost, VSR_REQUEST_COMMAND, 0, &old_body};
    check_entry(joining, &executed);
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static void lost_store(void)
{
    struct fixture f = start(&group, 2, false);
    struct mem_node *joining = f.nodes[JOINING];
    mem_node_crash(joining);
    mem_node_lose_disk(joining);
    CHECK(mem_node_restart(joining, (struct vsr_id){JOINING, 3}) == VSR_OK);
    for (uint32_t k = 0; k < 20; k++) {
        tick(&f, 1u << OLD);
        CHECK(status(joining).state != VSR_STATE_NORMAL);
    }
    CHECK(f.primary_answer); /* It heard the later primary, but not a quorum. */
    join_all(&f);
    mem_cluster_destroy(f.cluster);
}

/* Boot a missing store once to persist its identity and debt. Then seed
 * just the flushed ballot promise, as if an earlier run had made it. */
static void restart_with_promise(struct fixture *f, bool lost_disk,
                                 uint64_t promised)
{
    struct mem_node *node = f->nodes[JOINING];
    mem_node_crash(node);
    if (lost_disk) {
        mem_node_lose_disk(node);
        CHECK(mem_node_restart(node, (struct vsr_id){JOINING, 3}) == VSR_OK);
        CHECK(mem_node_time(node, f->now).consumed == 1);
        pump(f, UINT32_MAX);
        CHECK(status(node).state == VSR_STATE_RECOVERING);
        mem_node_crash(node);
    }
    const struct vsr_recovered *saved = durable(node);
    CHECK(saved != NULL && saved->hard.last_normal_view == 0);
    struct vsr_hard_state hard = saved->hard;
    CHECK(hard.recovery_owed == (lost_disk ? VSR_OWED_STORE : VSR_OWED_NONE));
    CHECK(hard.committed == (lost_disk ? 0u : 3u));
    hard.promised = promised;
    mem_node_seed_hard(node, &hard);
    CHECK(mem_node_restart(node, (struct vsr_id){JOINING, 4}) == VSR_OK);
    CHECK(mem_node_time(node, f->now).consumed == 1);
    pump(f, UINT32_MAX);
}

static void higher_promise(void)
{
    struct fixture f = start(&group, 2, false);
    struct mem_node *joining = f.nodes[JOINING];
    const uint64_t promised = VSR_VIEW_FIRST(2);
    restart_with_promise(&f, false, promised);
    f.watch = WATCH_QUORUM;
    for (uint32_t k = 0; k < 20; k++) {
        tick(&f, 1u << OLD);
        CHECK(status(joining).restart == 0);
    }
    const struct vsr_status s = status(joining);
    CHECK(f.primary_answer && !f.backup_answer && s.view == VSR_VIEW_FIRST(1));
    CHECK(s.state == VSR_STATE_RECOVERING && s.committed == 3 &&
          s.applied == 3);
    CHECK(durable(joining)->hard.promised == promised);
    CHECK(saved_result(joining) != NULL);

    /* OLD must first join number 1 before it can give the second answer. */
    CHECK(status(f.nodes[OLD]).restart == 0);
    join_all(&f);
    CHECK(f.backup_answer && durable(joining)->hard.promised == promised);
    mem_cluster_destroy(f.cluster);
}

static void lost_store_with_promise(void)
{
    struct fixture f = start(&group, 2, false);
    struct mem_node *joining = f.nodes[JOINING];
    const uint64_t promised = VSR_VIEW_FIRST(1);
    restart_with_promise(&f, true, promised);
    for (uint32_t k = 0; k < 100 && !joined(joining); k++)
        tick(&f, 1u << OLD);
    CHECK(joined(joining) && f.primary_answer && !f.backup_answer);
    CHECK(status(f.nodes[OLD]).restart == 0);
    check_after(joining, VSR_STATE_NORMAL);
    CHECK(durable(joining)->hard.promised == promised);
    CHECK(durable(joining)->hard.recovery_owed == VSR_OWED_NONE);
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static void live_view_change(void)
{
    struct fixture f = start(&group, 2, false);
    struct mem_node *joining = f.nodes[JOINING];
    const uint32_t isolate = 1u << JOINING;
    for (uint32_t k = 0;
         k < 100 && (!joined(f.nodes[OLD]) ||
                     status(joining).state != VSR_STATE_VIEW_CHANGE);
         k++)
        tick(&f, isolate);
    CHECK(joined(f.nodes[OLD]));
    struct vsr_status s = status(joining);
    CHECK(s.state == VSR_STATE_VIEW_CHANGE && s.view > 0);
    CHECK(VSR_VIEW_RESTART(s.view) == 0 && s.restart == 0);
    CHECK(s.committed == 3 && s.applied == 3);

    /* Deliver one heartbeat from the live later primary, but no answers to
     * the recovery that it starts. Keep the old history on disk meanwhile. */
    const struct vsr_status primary = status(f.nodes[PRIMARY]);
    CHECK(primary.state == VSR_STATE_NORMAL && primary.primary == PRIMARY);
    bool delivered = false;
    for (uint32_t k = 0; k < 10 && !delivered; k++) {
        advance_time(&f);
        drain_effects(&f);
        for (size_t i = 0; i < mem_cluster_messages(f.cluster); i++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(f.cluster, i, &to);
            if (to == JOINING && m->from == PRIMARY &&
                m->type == VSR_MSG_COMMIT && m->view == primary.view) {
                CHECK(mem_cluster_deliver(f.cluster, i));
                delivered = true;
                break;
            }
        }
        pump(&f, isolate);
    }
    CHECK(delivered);
    s = status(joining);
    CHECK(s.state == VSR_STATE_RECOVERING && s.view == primary.view);
    CHECK(s.restart == 0 && s.committed == 3 && s.applied == 3);
    const struct vsr_recovered *saved = durable(joining);
    CHECK(saved != NULL && saved->hard.state == VSR_HARD_RECOVERING);
    CHECK(saved->hard.view == primary.view &&
          saved->hard.last_normal_view == 0);

    const struct vsr_request retry = {lost, 0, VSR_REQUEST_COMMAND, 0,
                                      &old_body};
    request(joining, &retry, 1);
    const struct vsr_read_barrier barrier = {1, VSR_NO_DEADLINE,
                                             VSR_READ_CAUSAL, 0};
    const struct vsr_event read = {VSR_EVENT_READ, 0, 2, &barrier, 1};
    CHECK(mem_node_event(joining, &read).consumed == 1);
    pump(&f, isolate);
    CHECK(mem_node_reads(joining) == 0 && mem_node_replies(joining) == 2);
    bool request_rejected = false, read_rejected = false;
    for (size_t i = 0; i < mem_node_replies(joining); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(joining, i, &route);
        CHECK(reply->flags == 0);
        if (route == 1) {
            CHECK(reply->status == VSR_REPLY_NOT_PRIMARY ||
                  reply->status == VSR_REPLY_BUSY);
            request_rejected = true;
        } else {
            CHECK(route == 2 && reply->status == VSR_REPLY_BUSY);
            read_rejected = true;
        }
    }
    CHECK(request_rejected && read_rejected);
    join_all(&f);
    CHECK(mem_node_reads(joining) == 0 && mem_node_replies(joining) == 2);
    mem_cluster_destroy(f.cluster);
}

static void witness(bool reboot)
{
    struct fixture f = start(&witness_group, 2, false);
    struct mem_node *primary = f.nodes[PRIMARY];
    struct mem_node *joining = f.nodes[JOINING];
    const struct vsr_event capture = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(primary, &capture).consumed == 1);
    pump(&f, UINT32_MAX);
    const struct vsr_recovered *r = durable(primary);
    CHECK(r != NULL && r->checkpoint != NULL && r->checkpoint->op == 2);
    CHECK(r->log_begin == 3);
    const struct vsr_id image = r->checkpoint->id;

    /* The primary has compacted its prefix and is the only full member in
     * the later number. The intact witness needs neither a second holder
     * nor an application image to adopt this anchor. */
    f.watch = WATCH_WITNESS;
    if (reboot)
        crash_at_restore(&f, joining, 3, VSR_STATE_RECOVERING, 0,
                         VSR_EPOCH_STEADY, 2, 1u << OLD);
    for (uint32_t k = 0; k < 100 && !joined(joining); k++)
        tick(&f, 1u << OLD);
    CHECK(joined(joining) && f.primary_answer);
    CHECK(status(f.nodes[OLD]).restart == 0);
    const struct vsr_status s = status(joining);
    CHECK(s.role == VSR_MEMBER_WITNESS && s.survived == 1);
    CHECK(s.checkpoint_op == 2 && s.committed == 2 && s.applied == 0);
    CHECK(mem_node_applied(joining) == 0);
    r = durable(joining);
    CHECK(r != NULL && r->checkpoint != NULL && r->checkpoint->op == 2);
    CHECK(r->checkpoint->id.hi == image.hi && r->checkpoint->id.lo == image.lo);
    CHECK(r->log_begin == 3 && r->log_end == 3 && r->hard.partial == 0);
    CHECK(r->hard.state == VSR_HARD_NORMAL &&
          r->hard.role == VSR_MEMBER_WITNESS);
    CHECK(r->hard.last_normal_view == VSR_VIEW_FIRST(1) + 1);
    CHECK(r->hard.committed == 2 && r->hard.survived == 1);
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static void warm_old(struct fixture *f, struct mem_node *node)
{
    for (uint32_t k = 0; k < 100; k++) {
        const struct vsr_status s = status(node);
        if (s.state == VSR_STATE_WARMING && s.applied == 3) {
            CHECK(s.restart == 0 && s.committed == 3 &&
                  s.role == VSR_MEMBER_FULL);
            check_entry(node, &before[1]);
            check_entry(node, &before[2]);
            const struct vsr_client_record *saved = saved_result(node);
            CHECK(saved != NULL && saved->op == 2);
            return;
        }
        tick(f, (1u << PRIMARY) | (1u << JOINING));
    }
    CHECK(false);
}

static void learner(bool reboot)
{
    struct fixture f = start(&group, 2, false);
    struct vsr_options options = mem_options(LEARNER, &group);
    options.start_mode = VSR_START_JOIN;
    options.join_role = VSR_MEMBER_FULL;
    struct mem_node *node = mem_cluster_add(f.cluster, &options);
    f.nodes[LEARNER] = node;
    warm_old(&f, node);
    mem_node_crash(node);
    CHECK(mem_node_restart(node, (struct vsr_id){LEARNER, 2}) == VSR_OK);
    warm_old(&f, node);

    /* Leave the restarted learner alive with its old state, then let it ask
     * the new primary. It must rebuild while remaining a learner. */
    const uint32_t cut = (1u << OLD) | (1u << JOINING);
    if (reboot) {
        /* Make the recovered base a real full image so a premature boot
         * INSTALL is observable, not just a genesis replay. */
        const struct vsr_event capture = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
        CHECK(mem_node_event(f.nodes[PRIMARY], &capture).consumed == 1);
        pump(&f, UINT32_MAX);
        CHECK(status(f.nodes[PRIMARY]).checkpoint_op == 2);
    }
    f.watch = WATCH_LEARNER;
    if (reboot)
        crash_at_restore(&f, node, 3, VSR_STATE_WARMING, 0, VSR_EPOCH_STEADY, 2,
                         cut);
    for (uint32_t k = 0; k < 100 && status(node).restart == 0; k++)
        tick(&f, cut);
    check_after(node, VSR_STATE_WARMING);
    CHECK(mem_node_checksum(node) == mem_node_checksum(f.nodes[PRIMARY]));
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static bool steady(struct mem_node *node)
{
    const struct vsr_status s = status(node);
    return s.state == VSR_STATE_NORMAL && s.epoch == 1 &&
           s.configuration->phase == VSR_EPOCH_STEADY;
}

static void later_epoch(uint32_t boundary, bool reboot)
{
    struct fixture f = start(&group, boundary - 1, false);
    struct mem_node *primary = f.nodes[PRIMARY];
    struct mem_node *joining = f.nodes[JOINING];
    const uint32_t isolate = 1u << JOINING;
    for (uint32_t k = 0; k < 100 && !joined(f.nodes[OLD]); k++)
        tick(&f, isolate);
    CHECK(joined(f.nodes[OLD]));

    const struct vsr_request request = {
        {{50, 1}, 1}, 0, VSR_REQUEST_RECONFIGURE, 0, &next};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, 1, &request, 1};
    CHECK(mem_node_event(primary, &event).consumed == 1);
    for (uint32_t k = 0; k < 100 && !steady(primary); k++)
        tick(&f, isolate);
    CHECK(steady(primary) && status(primary).committed == boundary);
    CHECK(status(joining).epoch == 0 && status(joining).committed == 3);

    /* Its old disk and a newer seed prompt discovery. The real primary's
     * NEW_EPOCH, not an injected descriptor or a START_EPOCH, tells it the
     * new boundary. The old log holds a different entry at that position. */
    mem_node_crash(joining);
    mem_node_seed(joining, &next);
    CHECK(mem_node_restart(joining, (struct vsr_id){JOINING, 3}) == VSR_OK);
    CHECK(mem_node_time(joining, f.now).consumed == 1);
    pump(&f, isolate);
    const struct vsr_status old = status(joining);
    CHECK(old.state == VSR_STATE_NORMAL && old.epoch == 0 && old.restart == 0);
    CHECK(old.committed == 3 && old.applied == 3);
    const struct vsr_recovered *saved = durable(joining);
    CHECK(saved != NULL && saved->hard.state == VSR_HARD_NORMAL);
    f.watch = WATCH_EPOCH;
    f.boundary = boundary;
    if (reboot)
        crash_at_restore(&f, joining, 4, VSR_STATE_TRANSITIONING, 1,
                         VSR_EPOCH_TRANSFERRING, 0, 0);
    for (uint32_t k = 0; k < 100 && !steady(joining); k++)
        tick(&f, 0);
    CHECK(steady(joining) && f.new_epoch);
    CHECK(f.fenced && f.restored && f.installing);
    CHECK(status(joining).configuration->boundary == boundary);
    CHECK(saved_result(joining) == NULL);
    for (uint64_t op = 1; op < boundary; op++)
        check_entry(joining, &after[op - 1]);
    const struct vsr_entry reconfigure = {boundary,
                                          0,
                                          VSR_VIEW_FIRST(1),
                                          {{50, 1}, 1},
                                          VSR_REQUEST_RECONFIGURE,
                                          0,
                                          &next};
    check_entry(joining, &reconfigure);
    CHECK(mem_node_history(joining, boundary + 1) == NULL);
    CHECK(mem_node_checksum(joining) == mem_node_checksum(primary));
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

/* In the same epoch, the durable RESTORE can go below a boundary this
 * replica had already installed. Boot must accept that STEADY record, but
 * not vote or replay the retained log until it has chosen the later history. */
static void steady_epoch(void)
{
    const struct vsr_epoch installed = {&next, &group, 1, VSR_EPOCH_STEADY, 0};
    struct fixture f = {.cluster = mem_cluster_create()};
    for (uint64_t i = 1; i <= MEMBERS; i++)
        seed(&f, &group, i, 2, false, &installed);
    pump(&f, UINT32_MAX);
    struct mem_node *joining = f.nodes[JOINING];
    struct mem_node *primary = f.nodes[PRIMARY];
    CHECK(steady(joining) && status(joining).committed == 3);
    CHECK(steady(primary) && status(primary).committed == 2);
    CHECK(saved_result(joining) != NULL);

    const uint32_t cut = 1u << OLD;
    crash_at_restore(&f, joining, 3, VSR_STATE_RECOVERING, 1, VSR_EPOCH_STEADY,
                     0, cut);
    for (uint32_t k = 0; k < 100 && !joined(joining); k++)
        tick(&f, cut);
    CHECK(joined(joining) && steady(joining));
    const struct vsr_recovered *r = durable(joining);
    CHECK(r != NULL && r->hard.state == VSR_HARD_NORMAL);
    CHECK(r->hard.last_normal_view == VSR_VIEW_FIRST(1));
    CHECK(r->hard.epoch->boundary == 1 && r->hard.partial == 0);
    CHECK(r->hard.committed == 2 && r->clients_through == 2 && r->log_end == 3);
    CHECK(status(joining).applied == 2 && mem_node_applied(joining) == 2);
    const struct vsr_entry boundary = {
        1, 0, 0, {{10, 1}, 1}, VSR_REQUEST_RECONFIGURE, 0, &next};
    struct vsr_entry later = after[1];
    later.epoch = 1;
    check_entry(joining, &boundary);
    check_entry(joining, &later);
    CHECK(saved_result(joining) == NULL &&
          mem_node_history(joining, 3) == NULL);
    CHECK(mem_node_checksum(joining) == mem_node_checksum(primary));
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static const struct vsr_message *
only_message(const struct fixture *f, uint64_t from, uint64_t to, uint32_t type)
{
    CHECK(mem_cluster_messages(f->cluster) == 1);
    uint64_t recipient;
    const struct vsr_message *m =
        mem_cluster_message(f->cluster, 0, &recipient);
    CHECK(m->from == from && recipient == to && m->type == type);
    return m;
}

static void check_unchanged(struct mem_node *node, struct vsr_status baseline)
{
    const struct vsr_status s = status(node);
    CHECK(s.state == baseline.state && s.role == baseline.role);
    CHECK(s.view == baseline.view && s.primary == baseline.primary);
    CHECK(s.epoch == baseline.epoch && s.restart == baseline.restart);
    CHECK(s.committed == baseline.committed && s.applied == baseline.applied);
    CHECK(s.survived == baseline.survived &&
          s.checkpoint_op == baseline.checkpoint_op);
    CHECK(s.stored_sequence == baseline.stored_sequence);
    CHECK(s.durable_sequence == baseline.durable_sequence);
}

static void propose_epoch(struct fixture *f,
                          const struct vsr_membership *membership)
{
    const struct vsr_request r = {{{51, 1}, membership->epoch},
                                  membership->epoch - 1,
                                  VSR_REQUEST_RECONFIGURE,
                                  0,
                                  membership};
    struct mem_node *primary = f->nodes[PRIMARY];
    CHECK(status(primary).primary == PRIMARY);
    request(primary, &r, membership->epoch + 1);
}

static void settle_epoch(struct fixture *f, uint64_t epoch)
{
    for (uint32_t k = 0; k < 100; k++) {
        tick(f, 0);
        uint32_t installed = 0;
        for (uint64_t id = 1; id <= MEMBERS; id++) {
            const struct vsr_status s = status(f->nodes[id]);
            if (s.epoch == epoch && s.restart == 1 &&
                s.state == VSR_STATE_NORMAL &&
                s.configuration->phase == VSR_EPOCH_STEADY)
                installed++;
        }
        if (installed == MEMBERS)
            return;
    }
    CHECK(false);
}

static void stale_epoch_promise(struct fixture *f)
{
    struct mem_node *primary = f->nodes[PRIMARY];
    f->hold_epoch_started = true;
    propose_epoch(f, &next);
    for (uint32_t k = 0; k < 100 && mem_cluster_messages(f->cluster) == 0; k++)
        tick(f, 0);
    const struct vsr_status before_vote = status(primary);
    CHECK(before_vote.state == VSR_STATE_NORMAL && before_vote.epoch == 1);
    CHECK(before_vote.configuration->phase == VSR_EPOCH_INSTALLED);
    CHECK(mem_cluster_messages(f->cluster) != 0);
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(f->cluster, 0, &to);
    CHECK(to == PRIMARY && m->from != PRIMARY &&
          m->type == VSR_MSG_EPOCH_STARTED);
    CHECK(m->view == before_vote.view &&
          m->number == before_vote.configuration->boundary);
    struct vsr_message stale = *m;
    stale.view = 0;
    inject(primary, &stale);
    pump(f, 0);
    check_unchanged(primary, before_vote);
    CHECK(status(primary).configuration->phase == VSR_EPOCH_INSTALLED);

    f->hold_epoch_started = false;
    settle_epoch(f, 1);
}

static bool same_nonce(struct vsr_nonce a, struct vsr_nonce b)
{
    return a.counter == b.counter && a.incarnation.hi == b.incarnation.hi &&
           a.incarnation.lo == b.incarnation.lo;
}

static void stale_messages(void)
{
    struct fixture f = start(&group, 2, false);
    join_all(&f);
    struct mem_node *primary = f.nodes[PRIMARY];
    const struct vsr_options options = mem_options(PRIMARY, &group);
    const struct vsr_request command = {
        {{60, 1}, 1}, 0, VSR_REQUEST_COMMAND, 0, &new_body};
    request(primary, &command, 1);
    pump(&f, UINT32_MAX);
    const struct vsr_status baseline = status(primary);
    CHECK(baseline.state == VSR_STATE_NORMAL && baseline.primary == PRIMARY);
    CHECK(baseline.restart == 1 && baseline.committed == 2);
    CHECK(durable(primary)->log_end == 4); /* An old ACK cannot commit op 3. */

    const struct vsr_epoch epoch0 = {&group, NULL, 0, VSR_EPOCH_STEADY, 0};
    const struct vsr_epoch epoch1 = {&next, &group, 3, VSR_EPOCH_INSTALLED, 0};
    const struct vsr_nonce nonce = {{OLD, 2}, 100};
    const struct vsr_log_state offer = {.revision = {{OLD, 2}, 4},
                                        .committed = 3,
                                        .log_begin = 1,
                                        .log_end = 4,
                                        .epoch = &epoch0};
    const struct vsr_prepare prepare = {{&before[2], 1, 0}, 3};
    const struct vsr_recovery question = {nonce, NULL};
    const struct vsr_recovery offered = {nonce, &offer};
    const struct vsr_fetch discovery = {.nonce = nonce,
                                        .max_bytes =
                                            options.limits.command_bytes +
                                            options.limits.manifest_bytes,
                                        .max_entries = 1};
    struct vsr_fetch range = discovery;
    range.nonce.counter++;
    range.first = 2;
    range.end = 3;
    const struct vsr_state_chunk discovered = {nonce, offer, 0, 0};
    struct vsr_state_chunk chunk = {nonce, offer, 2, 3};
    chunk.state.entries = (struct vsr_entries){&before[1], 1, 0};
    const struct vsr_state_chunk unavailable = {nonce, offer, 2, 2};
    const struct vsr_checkpoint checkpoint = {{OLD, 100}, 2, 0, &epoch0, {0}};
    const struct vsr_restart_call call = {.nonce = nonce, .epoch = &epoch0};
    const struct vsr_restart_answer answer = {.nonce = nonce, .state = &offer};
    const struct {
        uint32_t type;
        uint64_t from, epoch, number;
        const void *body;
    } traffic[] = {
        {VSR_MSG_PREPARE, OLD, 0, 3, &prepare},
        {VSR_MSG_PREPARE_OK, JOINING, 0, 3, NULL},
        {VSR_MSG_COMMIT, OLD, 0, 3, NULL},
        {VSR_MSG_START_VIEW_CHANGE, OLD, 0, 0, &nonce},
        {VSR_MSG_DO_VIEW_CHANGE, OLD, 0, 3, &offered},
        {VSR_MSG_START_VIEW, OLD, 0, 3, &offer},
        {VSR_MSG_RECOVERY, OLD, 0, 0, &question},
        {VSR_MSG_RECOVERY_RESPONSE, OLD, 0, 3, &offered},
        {VSR_MSG_GET_STATE, OLD, 0, 0, &discovery},
        {VSR_MSG_NEW_STATE, OLD, 0, 3, &discovered},
        {VSR_MSG_GET_LOG, OLD, 0, 0, &range},
        {VSR_MSG_LOG, OLD, 0, 3, &chunk},
        {VSR_MSG_STATE_UNAVAILABLE, OLD, 0, 3, &unavailable},
        {VSR_MSG_START_EPOCH, OLD, 1, 3, &epoch1},
        {VSR_MSG_EPOCH_STARTED, OLD, 1, 3, NULL},
        {VSR_MSG_NEW_EPOCH, OLD, 1, 3, &epoch1},
        {VSR_MSG_CHECKPOINT, OLD, 0, 2, &checkpoint},
        {VSR_MSG_READ_PROBE, OLD, 0, 2, &nonce},
        {VSR_MSG_READ_ACK, JOINING, 0, 2, &nonce},
        {VSR_MSG_RESTART_CALL, OLD, 0, 0, &call},
        {VSR_MSG_RESTART_ANSWER, OLD, 0, 0, &answer},
    };
    _Static_assert(sizeof(traffic) / sizeof(traffic[0]) ==
                       VSR_MSG_RESTART_ANSWER + 1,
                   "all message types must be screened");
    for (uint32_t i = 0; i < sizeof(traffic) / sizeof(traffic[0]); i++) {
        CHECK(traffic[i].type == i);
        const struct vsr_message m = {options.cluster,   traffic[i].epoch, 0,
                                      traffic[i].from,   traffic[i].type,  0,
                                      traffic[i].number, traffic[i].body};
        inject(primary, &m);
        drain_effects(&f);
        check_unchanged(primary, baseline);
        CHECK(mem_node_replies(primary) == 0 && mem_node_reads(primary) == 0);
        CHECK(durable(primary)->log_end == 4);
        if (m.type == VSR_MSG_RECOVERY) {
            const struct vsr_message *reply =
                only_message(&f, PRIMARY, OLD, VSR_MSG_RECOVERY_RESPONSE);
            const struct vsr_recovery *r = reply->body;
            CHECK(reply->view == baseline.view && reply->epoch == 0);
            CHECK(same_nonce(r->nonce, nonce) && r->state != NULL);
            CHECK(r->state->last_normal_view == baseline.view &&
                  r->state->committed == 2);
        } else if (m.type == VSR_MSG_GET_STATE || m.type == VSR_MSG_GET_LOG) {
            const struct vsr_message *reply = only_message(
                &f, PRIMARY, OLD,
                m.type == VSR_MSG_GET_STATE ? VSR_MSG_NEW_STATE : VSR_MSG_LOG);
            const struct vsr_state_chunk *r = reply->body;
            CHECK(reply->view == baseline.view && reply->epoch == 0);
            CHECK(r->state.last_normal_view == baseline.view &&
                  r->state.committed == 2);
            if (m.type == VSR_MSG_GET_STATE) {
                CHECK(same_nonce(r->nonce, discovery.nonce));
                CHECK(r->first == 0 && r->next == 0);
                range.revision = r->state.revision;
            } else {
                CHECK(same_nonce(r->nonce, range.nonce));
                CHECK(r->first == 2 && r->next == 3 &&
                      r->state.entries.count == 1);
                CHECK(mem_entry_equal(r->state.entries.entries, &after[1]));
            }
        } else if (m.type == VSR_MSG_RESTART_CALL &&
                   mem_cluster_messages(f.cluster) != 0) {
            /* The survey is not required by this test, but may be answered. */
            const struct vsr_message *reply =
                only_message(&f, PRIMARY, OLD, VSR_MSG_RESTART_ANSWER);
            const struct vsr_restart_answer *r = reply->body;
            CHECK(reply->view == baseline.view && reply->epoch == 0);
            CHECK(same_nonce(r->nonce, nonce) && r->hold.counter == 0);
        } else {
            CHECK(mem_cluster_messages(f.cluster) == 0);
        }
        if (mem_cluster_messages(f.cluster) != 0)
            mem_cluster_drop(f.cluster, 0);
    }

    /* The real new-number ACKs can commit that same pending position. */
    for (uint32_t k = 0; k < 100 && status(primary).applied < 3; k++)
        tick(&f, 0);
    CHECK(status(primary).committed == 3 && status(primary).applied == 3);
    const struct vsr_entry committed = {
        3, 0, baseline.view, command.id, command.type, 0, command.body};
    check_entry(primary, &committed);

    /* START_EPOCH for an earlier epoch is still a question, not a vote. Use
     * the previous descriptor of a real two-handoff history. */
    stale_epoch_promise(&f);
    const struct vsr_epoch left = {&next, &group,
                                   status(primary).configuration->boundary,
                                   VSR_EPOCH_INSTALLED, 0};
    const struct vsr_membership two = {2, members, MEMBERS, 1};
    propose_epoch(&f, &two);
    settle_epoch(&f, 2);
    const struct vsr_status current = status(primary);
    const struct vsr_message old_start = {
        options.cluster, 1,    0, OLD, VSR_MSG_START_EPOCH, 0,
        left.boundary,   &left};
    inject(primary, &old_start);
    drain_effects(&f);
    check_unchanged(primary, current);
    const struct vsr_message *reply =
        only_message(&f, PRIMARY, OLD, VSR_MSG_NEW_EPOCH);
    const struct vsr_epoch *descriptor = reply->body;
    CHECK(reply->view == current.view && reply->epoch == 2);
    CHECK(reply->number == current.configuration->boundary);
    CHECK(descriptor->current->epoch == 2 && descriptor->previous->epoch == 1);
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static void stale_witness_advertisement(void)
{
    struct fixture f = start(&witness_group, 2, false);
    struct mem_node *witness_node = f.nodes[JOINING];
    for (uint32_t k = 0;
         k < 100 && (!joined(f.nodes[OLD]) || !joined(witness_node)); k++)
        tick(&f, 0);
    CHECK(joined(f.nodes[OLD]) && joined(witness_node));
    CHECK(status(witness_node).checkpoint_op == 0);
    CHECK(durable(witness_node)->log_begin == 1);

    /* One real advertisement is not enough. An older-number ad from the
     * other full replica must not supply the missing coverage. */
    const struct vsr_event capture = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(f.nodes[PRIMARY], &capture).consumed == 1);
    drain_effects(&f);
    bool advertised = false;
    for (size_t i = 0; i < mem_cluster_messages(f.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(f.cluster, i, &to);
        advertised |= to == JOINING && m->type == VSR_MSG_CHECKPOINT &&
                      m->from == PRIMARY && m->number == 2 &&
                      VSR_VIEW_RESTART(m->view) == 1;
    }
    CHECK(advertised);
    pump(&f, 0);
    const struct vsr_status baseline = status(witness_node);
    CHECK(baseline.checkpoint_op == 0 && baseline.committed == 2);
    const struct vsr_epoch epoch = {&witness_group, NULL, 0, VSR_EPOCH_STEADY,
                                    0};
    const struct vsr_checkpoint checkpoint = {{OLD, 100}, 2, 0, &epoch, {0}};
    const struct vsr_message old_ad = {mem_options(OLD, &witness_group).cluster,
                                       0,
                                       0,
                                       OLD,
                                       VSR_MSG_CHECKPOINT,
                                       0,
                                       2,
                                       &checkpoint};
    inject(witness_node, &old_ad);
    pump(&f, 0);
    check_unchanged(witness_node, baseline);
    CHECK(durable(witness_node)->log_begin == 1);

    CHECK(mem_node_event(f.nodes[OLD], &capture).consumed == 1);
    pump(&f, 0);
    CHECK(status(witness_node).checkpoint_op == 2);
    CHECK(durable(witness_node)->log_begin == 3);
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

static void undecided_boundary(void)
{
    struct fixture f = start(&group, 2, true);
    struct mem_node *primary = f.nodes[PRIMARY];
    struct mem_node *joining = f.nodes[JOINING];
    const uint32_t isolate = 1u << OLD;
    const struct vsr_recovered *r = durable(primary);
    CHECK(r != NULL && r->log_end == 4 && r->hard.committed == 2);

    /* Keep the only possible acknowledgment from settling the boundary
     * until we've seen the join complete in epoch 0. */
    f.drop_boundary_ack = true;
    for (uint32_t k = 0;
         k < 100 && (!joined(joining) || !f.dropped_boundary_ack); k++)
        tick(&f, isolate);
    CHECK(joined(joining) && f.primary_answer && f.dropped_boundary_ack);
    CHECK(status(joining).epoch == 0 && status(joining).committed == 2);
    CHECK(status(primary).epoch == 0 && status(primary).committed == 2);
    r = durable(joining);
    CHECK(r != NULL && r->hard.state == VSR_HARD_NORMAL && r->log_end == 4);
    const struct mem_store *store = mem_node_store(joining);
    const struct vsr_entry *stored =
        mem_store_entry(store, mem_store_durable(store), 3);
    CHECK(stored != NULL && mem_entry_equal(stored, &after[2]));

    f.drop_boundary_ack = false;
    for (uint32_t k = 0; k < 100 && (!steady(primary) || !steady(joining)); k++)
        tick(&f, isolate);
    CHECK(steady(primary) && steady(joining));
    CHECK(status(f.nodes[OLD]).restart == 0);
    CHECK(status(primary).committed == 3 && status(joining).committed == 3);
    check_entry(joining, &after[2]);
    mem_cluster_check(f.cluster);
    mem_cluster_destroy(f.cluster);
}

int main(void)
{
    intact_store();
    lost_store();
    higher_promise();
    lost_store_with_promise();
    live_view_change();
    witness(false);
    witness(true);
    learner(false);
    learner(true);
    later_epoch(3, false);
    later_epoch(2, false);
    later_epoch(2, true);
    steady_epoch();
    stale_messages();
    stale_witness_advertisement();
    undecided_boundary();
    return 0;
}
