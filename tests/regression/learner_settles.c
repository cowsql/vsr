#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A learner that restarted without durable state owes a quorum recovery, since
 * it can't know that it never voted. It settles that debt while it warms up, by
 * asking a quorum of the group it follows (docs/protocol.md "Restart and
 * persistence": "A learner can settle the debt before any group names it").
 *
 * From `tests/fuzzy/iocluster 170 1 200 quiet 188`: two learners crashed with
 * nothing durable and were admitted into a group of three with f = 1. Both then
 * needed two answers, and only one member could give one, so the handoff never
 * finished.
 *
 * Epoch 0 is members 1, 2 and 3, and member 1 leads its view 0. Replicas 4 and 5
 * are learners.
 *
 * - admitted is that schedule: both lose their stores, warm up, and the next
 *   group names both. One of them is a witness in a variant.
 * - boundary has the learner ask a group whose history ends in a RECONFIGURE,
 *   which isn't committed, or which the primary knows to be committed. It still
 *   owes, and recovers from a quorum of the next epoch. A witness has nothing to
 *   apply, so only commit notification tells it of a committed one.
 * - few has too few members answer, then enough but not the primary, then a
 *   backup that a later view has left behind. The learner owes as long, and
 *   follows the group all the while.
 * - views has one member answer in view 0 and the primary of view 1 in view 1, in
 *   one round of the learner. They don't add up.
 * - stored crashes the learner around the STORE that records what it settled.
 *   Only once that is durable does a restart owe nothing.
 * - sleeps lets time pass as the learner's host does, from one deadline to the
 *   next. It asks the quorum and follows the group in turn, and stores nothing
 *   for it.
 * - together has a busy primary hear from both learners before it can answer
 *   either: it keeps the later request, and both settle.
 * - intact restarts both learners with replicated stores. A learner that
 *   never owed a recovery still owes none, but a recorded lost-store debt
 *   survives; neither can obtain a quorum's answers while warming up. */

enum { NODES = 5 };
enum { P, N, O, L, X }; /* P leads view 0, N view 1. L and X are learners. */

static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                 {2, VSR_MEMBER_FULL, 0},
                                                 {3, VSR_MEMBER_FULL, 0},
                                                 {4, VSR_MEMBER_FULL, 0},
                                                 {5, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership seed = {0, members, 3, 1};

/* When stored crashes the learner: before the STORE that ends its debt runs,
 * before the SYNC after it does, or once that has. */
enum moment { NEVER, BEFORE_STORE, BEFORE_SYNC, AFTER_SYNC };

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint32_t durability;
    uint64_t retry_ns;   /* The learners', or 0 for what mem_options gives. */
    uint64_t now[NODES]; /* Each replica's clock. */
    uint64_t incarnation;
    uint64_t writes;
    uint32_t cut;  /* Nothing reaches them or leaves them. */
    uint32_t mute; /* Members whose answers to a RECOVERY are lost. */
    uint32_t busy; /* Members whose STOREs don't run. */
    uint64_t committed_offer; /* Boundary presented by the old-epoch fixture. */
    bool unprepared;          /* PREPAREs are lost. */
    uint32_t answers; /* RECOVERY_RESPONSEs delivered to L, by sender. */
    uint32_t replies; /* And how many P has sent to any learner. */
    uint32_t asked;   /* The learners whose RECOVERY reached P. */
    uint32_t asks;    /* RECOVERYs that L has sent... */
    uint32_t follows; /* ...and GET_STATEs. */
    enum moment moment;
} g;

static uint32_t bit(uint32_t i)
{
    return UINT32_C(1) << i;
}

static const uint32_t learners = 1 << L | 1 << X;
static const uint32_t everyone = UINT32_MAX;

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool alive(uint32_t i)
{
    return g.nodes[i] != NULL && mem_node_alive(g.nodes[i]);
}

static bool steady(uint32_t i, uint32_t state, uint64_t epoch)
{
    return status(i).state == state && status(i).epoch == epoch &&
           status(i).configuration->phase == VSR_EPOCH_STEADY;
}

/* What the learner's store records of its debt. It began empty with this run,
 * or it is durable. */
static bool owes(uint32_t i)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    const struct vsr_recovered *record =
        mem_store_recovered(store, mem_store_readable(store));
    CHECK(record != NULL);
    return record->hard.recovery_owed != 0;
}

static const struct vsr_hard_state *hard_of(const struct vsr_op *op)
{
    const struct vsr_store *store = op->data;
    for (uint32_t i = 0; op->type == VSR_OP_STORE && i < store->count; i++)
        if (store->changes[i].type == VSR_STORE_HARD_STATE)
            return store->changes[i].data;
    return NULL;
}

/* Crashes L when g.moment has come; true once it has. */
static bool crashes(size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[L], effect);
    const struct vsr_hard_state *hard = hard_of(op);
    if (g.moment == BEFORE_STORE && (hard == NULL || hard->recovery_owed != 0))
        return false;
    if (g.moment != BEFORE_STORE && (op->type != VSR_OP_SYNC || owes(L)))
        return false;
    if (g.moment == AFTER_SYNC)
        CHECK(mem_node_execute(g.nodes[L], effect, VSR_IO_OK));
    g.moment = NEVER;
    mem_node_crash(g.nodes[L]);
    return true;
}

static bool held(uint32_t i, size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[i], effect);
    return (g.busy & bit(i)) != 0 && op->type == VSR_OP_STORE;
}

static bool lost(const struct vsr_message *m, uint32_t to)
{
    const uint32_t from = (uint32_t)m->from - 1;
    return (g.cut & (bit(from) | bit(to))) != 0 ||
           (m->type == VSR_MSG_RECOVERY_RESPONSE && (g.mute & bit(from))) ||
           (m->type == VSR_MSG_PREPARE && g.unprepared) ||
           (m->type == VSR_MSG_PREPARE_OK && to == P && m->epoch == 0 &&
            g.committed_offer != 0 && m->number >= g.committed_offer);
}

static bool deliver(size_t index)
{
    uint64_t id;
    const struct vsr_message *m = mem_cluster_message(g.cluster, index, &id);
    const uint32_t to = (uint32_t)id - 1;
    const uint32_t from = (uint32_t)m->from - 1;
    const uint32_t type = m->type;
    const bool drop = lost(m, to);
    if (drop)
        mem_cluster_drop(g.cluster, index);
    else {
        const bool fixture =
            g.committed_offer != 0 && m->epoch == 0 && from == P && to == L &&
            m->number >= g.committed_offer &&
            (type == VSR_MSG_RECOVERY_RESPONSE || type == VSR_MSG_NEW_STATE);
        if (!(fixture ? mem_cluster_deliver_offer_as_committed(
                            g.cluster, index, g.committed_offer)
                      : mem_cluster_deliver(g.cluster, index)))
            return false;
    }
    g.asks += type == VSR_MSG_RECOVERY && from == L;
    g.follows += type == VSR_MSG_GET_STATE && from == L;
    if (drop)
        return true;
    if (type == VSR_MSG_RECOVERY_RESPONSE && to == L)
        g.answers |= bit(from);
    if (type == VSR_MSG_RECOVERY_RESPONSE && from == P)
        g.replies++;
    if (type == VSR_MSG_RECOVERY && to == P)
        g.asked |= bit(from);
    return true;
}

/* Steps every member and the network until nothing is left. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            if (!alive(i))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                if (i == L && g.moment != NEVER && crashes(j)) {
                    progress = true;
                    break;
                }
                if (!held(i, j) &&
                    mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            if (deliver(i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Time passes for some replicas only. */
static void run(uint32_t ticks, uint32_t some)
{
    for (uint32_t k = 0; k < ticks; k++) {
        for (uint32_t i = 0; i < NODES; i++) {
            uint32_t tries = 0;
            if ((some & bit(i)) == 0)
                continue;
            g.now[i]++;
            if (!alive(i))
                continue;
            while (mem_node_time(g.nodes[i], g.now[i]).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

static void submit(uint32_t at, uint64_t client, uint32_t type,
                   const void *body)
{
    const struct vsr_request rq = {
        {{client, 1}, 1}, status(at).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &rq, 1};
    CHECK(mem_node_event(g.nodes[at], &event).consumed == 1);
    pump();
}

/* Each write is the only one of its client. */
static void write_text(uint32_t at)
{
    const struct vsr_span span = {"write", 5};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(at, 50 + g.writes++, VSR_REQUEST_COMMAND, &body);
}

/* The last write, told OK. */
static void check_write(uint32_t at)
{
    bool answered = false;
    write_text(at);
    run(12, everyone);
    for (size_t i = 0; i < mem_node_replies(g.nodes[at]); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(g.nodes[at], i, &route);
        answered |= route == 49 + g.writes && reply->status == VSR_REPLY_OK;
    }
    CHECK(answered);
}

static void reconfigure(const struct vsr_member *group, uint32_t count,
                        uint32_t faults)
{
    const struct vsr_membership next = {status(P).epoch + 1, group, count,
                                        faults};
    submit(P, 900 + next.epoch, VSR_REQUEST_RECONFIGURE, &next);
}

static void start(uint32_t durability)
{
    memset(&g, 0, sizeof(g));
    g.durability = durability;
    g.incarnation = 900;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < seed.count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &seed);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1, everyone);
    check_write(P);
}

static bool warm(uint32_t i)
{
    return steady(i, VSR_STATE_WARMING, 0) &&
           status(i).committed == status(P).committed;
}

static void restart(uint32_t i)
{
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
}

/* Replicas that never voted warm up and lose their stores at once. No answer
 * reaches them until the caller says so. */
static void lose_learners(uint32_t some, uint32_t witness)
{
    for (uint32_t i = L; i < NODES; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &seed);
        if ((some & bit(i)) == 0)
            continue;
        o.durability = g.durability;
        o.start_mode = VSR_START_JOIN;
        if (g.retry_ns != 0)
            o.retry_ns = g.retry_ns;
        o.join_role = i == witness ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(30, everyone);
    for (uint32_t i = L; i < NODES; i++) {
        if ((some & bit(i)) == 0)
            continue;
        CHECK(warm(i) && !owes(i));
        mem_node_crash(g.nodes[i]);
        if (g.durability == VSR_DURABLE)
            mem_node_lose_disk(g.nodes[i]);
        CHECK(mem_store_durable(mem_node_store(g.nodes[i])) == 0);
    }
    g.mute = everyone;
    for (uint32_t i = L; i < NODES; i++)
        if ((some & bit(i)) != 0)
            restart(i);
    run(15, everyone);
    for (uint32_t i = L; i < NODES; i++)
        if ((some & bit(i)) != 0)
            CHECK(warm(i) && owes(i));
    g.mute = 0;
}

/* The next group is member 1 and both learners, and f is 1. */
static void admitted(uint32_t durability, uint32_t witness)
{
    const struct vsr_member group[] = {
        members[P],
        members[L],
        {X + 1, witness == X ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL, 0}};
    start(durability);
    lose_learners(learners, witness);
    run(50, everyone);
    CHECK(warm(L) && warm(X));
    reconfigure(group, 3, 1);
    run(200, everyone);
    for (uint32_t i = 0; i < NODES; i++)
        if (i != N && i != O)
            CHECK(steady(i, VSR_STATE_NORMAL, 1));
    check_write(P);
    for (uint32_t i = L; i < NODES; i++)
        CHECK(status(i).committed == status(P).committed && !owes(i));
    mem_cluster_destroy(g.cluster);
}

static const struct vsr_member with_l[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {4, VSR_MEMBER_FULL, 0}};
static const struct vsr_member with_witness[] = {{1, VSR_MEMBER_FULL, 0},
                                                 {2, VSR_MEMBER_FULL, 0},
                                                 {4, VSR_MEMBER_WITNESS, 0}};

/* L is in epoch 1 with members 1 and 2, and N doesn't answer it: one answer is
 * too few. Both must, since it needs two. */
static void check_recovers(void)
{
    g.mute = bit(N);
    run(60, everyone);
    CHECK(steady(P, VSR_STATE_NORMAL, 1) && steady(N, VSR_STATE_NORMAL, 1));
    CHECK(status(L).epoch == 1 && status(L).state == VSR_STATE_RECOVERING);
    CHECK(owes(L));
    g.mute = 0;
    run(40, everyone);
    CHECK(steady(L, VSR_STATE_NORMAL, 1) && !owes(L));
    check_write(P);
}

/* P and N answer L in epoch 0, P with a history ending in RECONFIGURE.
 * A primary now enters the new epoch when it commits that entry, so it
 * cannot be kept NORMAL in the old epoch by stalling a final SEND. Exercise
 * the committed-offer receive path by presenting the boundary in the
 * commitment of P's real old-epoch offer and chunks. Keep the actual old
 * quorum's votes from P until L has processed them. */
static void boundary(uint32_t durability, bool committed, uint32_t witness)
{
    start(durability);
    lose_learners(bit(L), witness);
    const uint64_t op = status(P).committed + 1;
    CHECK(owes(L));
    g.answers = 0;
    g.committed_offer = committed ? op : 0;
    g.unprepared = !committed;
    reconfigure(witness == L ? with_witness : with_l, 3, 1);
    CHECK(status(P).state == VSR_STATE_NORMAL && status(P).epoch == 0);
    CHECK(status(P).committed == op - 1);
    CHECK(status(N).state == VSR_STATE_NORMAL && status(N).epoch == 0);
    run(60, bit(L));
    CHECK((g.answers & (bit(P) | bit(N))) == (bit(P) | bit(N)));
    const struct mem_store *store = mem_node_store(g.nodes[L]);
    const struct vsr_entry *last =
        mem_store_entry(store, mem_store_readable(store), op);
    CHECK(last != NULL && last->type == VSR_REQUEST_RECONFIGURE);
    CHECK(owes(L));
    CHECK(status(L).epoch == (committed ? 1 : 0));
    g.mute = bit(N);
    g.committed_offer = 0;
    g.unprepared = false;
    check_recovers();
    mem_cluster_destroy(g.cluster);
}

/* The learner goes on owing, and holds whatever the group commits. Two
 * heartbeats end the round that counts answers of the members before these. */
static void check_follows(uint32_t at, uint32_t answering)
{
    g.mute = everyone;
    run(20, everyone);
    g.answers = 0;
    g.mute = everyone & ~answering;
    for (uint32_t k = 0; k < 4; k++) {
        check_write(at);
        run(30, everyone);
        CHECK(steady(L, VSR_STATE_WARMING, 0) && owes(L));
        CHECK(status(L).committed == status(at).committed);
    }
    CHECK(g.answers == (answering & ~g.cut));
}

static void few(uint32_t durability)
{
    start(durability);
    lose_learners(bit(L), NODES);
    check_follows(P, 0);
    check_follows(P, bit(P));
    check_follows(P, bit(N) | bit(O));

    /* Without P the others go on in view 1, which N leads. Then O answers
     * alone, and N's silence leaves L without the primary. */
    g.mute = everyone;
    g.cut = bit(P);
    run(200, everyone);
    CHECK(steady(N, VSR_STATE_NORMAL, 0) && status(N).view == 1);
    CHECK(steady(O, VSR_STATE_NORMAL, 0) && status(O).view == 1);
    check_follows(N, bit(O));

    /* Both answer, the primary of their view among them. */
    g.mute = 0;
    run(50, everyone);
    CHECK(steady(L, VSR_STATE_WARMING, 0) && !owes(L));
    mem_cluster_destroy(g.cluster);
}

/* L's round is the first after a discovery, so O answers as it begins. L's clock
 * stands still while the others change view, and then it asks once more. */
static void views(uint32_t durability)
{
    start(durability);
    lose_learners(bit(L), NODES);
    g.mute = everyone;
    g.follows = 0;
    for (uint32_t k = 0; k < 100 && g.follows == 0; k++)
        run(1, everyone);
    g.answers = 0;
    g.mute = everyone & ~bit(O);
    for (uint32_t k = 0; k < 100 && g.answers == 0; k++)
        run(1, everyone);
    CHECK(g.answers == bit(O) && status(O).view == 0);
    g.cut = bit(P);
    run(200, everyone & ~bit(L));
    CHECK(steady(N, VSR_STATE_NORMAL, 0) && status(N).view == 1);
    CHECK(steady(O, VSR_STATE_NORMAL, 0) && status(O).view == 1);
    g.mute = everyone & ~bit(N);
    run(9, bit(L));
    CHECK(g.answers == (bit(O) | bit(N)));
    run(40, everyone);
    CHECK(steady(L, VSR_STATE_WARMING, 0) && owes(L));
    g.mute = 0;
    run(50, everyone);
    CHECK(!owes(L));
    mem_cluster_destroy(g.cluster);
}

static void stored(enum moment moment)
{
    start(VSR_DURABLE);
    lose_learners(bit(L), NODES);
    g.moment = moment;
    for (uint32_t k = 0; k < 100 && alive(L); k++)
        run(1, everyone);
    CHECK(!alive(L));
    const struct mem_store *store = mem_node_store(g.nodes[L]);
    const struct vsr_recovered *record =
        mem_store_recovered(store, mem_store_durable(store));
    CHECK(record != NULL);
    CHECK(record->hard.recovery_owed ==
          (moment == AFTER_SYNC ? VSR_OWED_NONE : VSR_OWED_STORE));
    g.mute = everyone;
    restart(L);
    run(50, everyone);
    CHECK(warm(L) && owes(L) == (moment != AFTER_SYNC));
    reconfigure(with_l, 3, 1);
    if (moment != AFTER_SYNC) {
        check_recovers();
    } else {
        run(60, everyone);
        CHECK(steady(L, VSR_STATE_NORMAL, 1));
        check_write(P);
    }
    mem_cluster_destroy(g.cluster);
}

/* No answer arrives, and nothing is committed. A retry comes later than the
 * next heartbeat, so only the heartbeat can end the turn of a round that asks.
 * That heartbeat is the round's own: one discovery that went unanswered has moved
 * the learner's turns away from those at which its core wakes anyway. */
static void sleeps(void)
{
    start(VSR_DURABLE);
    g.retry_ns = 25;
    lose_learners(bit(L), NODES);
    g.mute = everyone;
    g.follows = 0;
    g.cut = bit(L);
    for (uint32_t k = 0; k < 100 && g.follows == 0; k++)
        run(1, everyone);
    g.cut = 0;
    const uint64_t stored = status(L).stored_sequence;
    const uint64_t end = g.now[L] + 400;
    uint64_t asked_at = 0;
    uint32_t turns = 0;
    g.asks = g.follows = 0;
    while (g.now[L] < end) {
        const struct mem_step s = mem_node_event(g.nodes[L], NULL);
        const uint32_t asks = g.asks, follows = g.follows;
        CHECK(s.deadline > g.now[L] && s.deadline != VSR_NO_DEADLINE);
        g.now[L] = s.deadline - 1;
        run(1, bit(L));
        if (g.follows != follows && asked_at != 0) {
            CHECK(g.now[L] == asked_at + 10);
            asked_at = 0;
            turns++;
        }
        if (g.asks != asks) {
            CHECK(g.asks == asks + seed.count);
            asked_at = g.now[L];
        }
    }
    CHECK(turns >= 17);
    CHECK(status(L).stored_sequence == stored && owes(L));
    mem_cluster_destroy(g.cluster);
}

static void together(uint32_t durability)
{
    start(durability);
    lose_learners(learners, NODES);
    g.asked = 0;
    g.busy = bit(P);
    write_text(P);
    for (uint32_t k = 0; k < 100 && g.asked != learners; k++)
        run(1, learners);
    CHECK(g.asked == learners);
    g.replies = 0;
    g.busy = 0;
    pump();
    CHECK(g.replies == 1);
    run(60, everyone);
    for (uint32_t i = L; i < NODES; i++)
        CHECK(warm(i) && !owes(i));
    mem_cluster_destroy(g.cluster);
}

static void intact(void)
{
    const struct vsr_member group[] = {members[P], members[L], members[X]};
    start(VSR_REPLICATED);
    lose_learners(bit(X), NODES);

    struct vsr_options options = mem_options(L + 1, &seed);
    options.durability = VSR_REPLICATED;
    options.start_mode = VSR_START_JOIN;
    options.join_role = VSR_MEMBER_FULL;
    g.nodes[L] = mem_cluster_add(g.cluster, &options);
    g.mute = everyone;
    run(30, everyone);
    CHECK(warm(L) && !owes(L));
    CHECK(warm(X) && owes(X));
    g.asks = g.asked = 0;

    for (uint32_t i = L; i < NODES; i++) {
        mem_node_flush(g.nodes[i]);
        mem_node_crash(g.nodes[i]);
        CHECK(mem_store_durable(mem_node_store(g.nodes[i])) != 0);
        restart(i);
    }
    run(40, everyone);
    CHECK(warm(L) && !owes(L));
    CHECK(warm(X) && owes(X));
    CHECK(g.asks == 0 && (g.asked & bit(X)) != 0);

    reconfigure(group, 3, 1);
    run(100, everyone);
    CHECK(steady(P, VSR_STATE_NORMAL, 1));
    CHECK(steady(L, VSR_STATE_NORMAL, 1));
    CHECK(status(X).epoch == 1 && status(X).state == VSR_STATE_RECOVERING);
    CHECK(owes(X));
    g.mute = 0;
    run(60, everyone);
    CHECK(steady(X, VSR_STATE_NORMAL, 1) && !owes(X));
    check_write(P);
    mem_cluster_destroy(g.cluster);
}

int main(int argc, char **argv)
{
    /* With an argument, only the schedules whose name starts with it. */
    const char *only = argc > 1 ? argv[1] : "";
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (strncmp(name, only, strlen(only)) == 0) {                          \
            printf("%s\n", name);                                              \
            (void)fflush(stdout);                                              \
            call;                                                              \
        }                                                                      \
    } while (0)
    RUN("admitted durable", admitted(VSR_DURABLE, NODES));
    RUN("admitted replicated", admitted(VSR_REPLICATED, NODES));
    RUN("admitted witness", admitted(VSR_DURABLE, X));
    RUN("boundary open durable", boundary(VSR_DURABLE, false, NODES));
    RUN("boundary open replicated", boundary(VSR_REPLICATED, false, NODES));
    RUN("boundary committed durable", boundary(VSR_DURABLE, true, NODES));
    RUN("boundary committed replicated", boundary(VSR_REPLICATED, true, NODES));
    RUN("boundary committed witness", boundary(VSR_DURABLE, true, L));
    RUN("few durable", few(VSR_DURABLE));
    RUN("few replicated", few(VSR_REPLICATED));
    RUN("views durable", views(VSR_DURABLE));
    RUN("views replicated", views(VSR_REPLICATED));
    RUN("stored before store", stored(BEFORE_STORE));
    RUN("stored before sync", stored(BEFORE_SYNC));
    RUN("stored after sync", stored(AFTER_SYNC));
    RUN("sleeps", sleeps());
    RUN("together durable", together(VSR_DURABLE));
    RUN("together replicated", together(VSR_REPLICATED));
    RUN("intact replicated", intact());
    return 0;
}
