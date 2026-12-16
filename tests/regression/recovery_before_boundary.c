#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A member that voted in the next epoch and lost its state must not come back
 * as a voter of the old one while that epoch's boundary is still undecided
 * (docs/protocol.md "Epoch handoff and witnesses": "A quorum recovery doesn't
 * complete in an epoch while the recovered history ends in an uncommitted
 * RECONFIGURE").
 *
 * Found by reading the code: the member acknowledges a write in the next epoch,
 * loses its state, and recovers in the old epoch from members that haven't heard
 * that the boundary committed. It then installed the next epoch directly,
 * without the write, while its acknowledgment from before the crash still
 * counted: the client was told OK, and the group elected a primary without the
 * write. No more than f members are ever without their state or unreachable, and
 * messages are only delayed or lost.
 *
 * - write is that schedule, up to the write that took the lost one's place.
 * - member is the same schedule, and checks at every step that the member is
 *   never NORMAL in the old epoch and that the others commit the boundary
 *   without it.
 * - handoff is the same schedule one epoch later. The member restarts with the
 *   seed of epoch 0, so its recovery in epoch 1 runs inside the handoff into
 *   epoch 1.
 * - discarded proves that the member comes back once log selection discards the
 *   boundary, and that its vote counts.
 * - removed proves that the rule holds for a member that the next group leaves
 *   out, and that it retires.
 * - restart crashes the member again while it waits, with its disk intact. */

enum { NODES = 5 };
enum { P, Q, A, C, D }; /* P leads view 0 of each epoch, Q view 1. */
/* What the first crash takes: the unflushed state, or the disk. */
enum mode { REPLICATED, DISK_LOST };
enum fate { DELIVER, HOLD, LOSE };

static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                 {2, VSR_MEMBER_FULL, 0},
                                                 {3, VSR_MEMBER_FULL, 0},
                                                 {4, VSR_MEMBER_FULL, 0},
                                                 {5, VSR_MEMBER_FULL, 0}};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    enum mode mode;
    uint64_t now;
    uint64_t incarnation;
    uint64_t epoch;    /* The old epoch, which the RECONFIGURE ends. */
    uint64_t boundary; /* The RECONFIGURE's op, or 0 before it is proposed. */
    /* Sets of members, as bits. */
    uint32_t cut;     /* Nothing reaches them or leaves them. */
    uint32_t apart;   /* Nothing passes between them and P. */
    uint32_t frozen;  /* What they send or are sent waits. */
    uint32_t unaware; /* What the next epoch sends them waits. */
    uint32_t misses;  /* They miss the RECONFIGURE as P proposed it. */
    bool silent;      /* P's old epoch says nothing of the commitment. */
    bool undecided;   /* Acknowledgments of the RECONFIGURE wait. */
    bool vote_held;   /* A's acknowledgments in the next epoch wait. */
    uint32_t watched; /* Never NORMAL in the old epoch; NODES watches none. */
} g;

static uint32_t bit(uint32_t i)
{
    return UINT32_C(1) << i;
}

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool normal(uint32_t i, uint64_t epoch)
{
    return status(i).state == VSR_STATE_NORMAL && status(i).epoch == epoch;
}

static bool held_vote(const struct vsr_message *m)
{
    return m->from == A + 1 && m->type == VSR_MSG_PREPARE_OK &&
           m->epoch == g.epoch + 1 && m->number > g.boundary;
}

static enum fate fate(const struct vsr_message *m, uint32_t to)
{
    const uint32_t from = (uint32_t)m->from - 1;
    const uint32_t ends = bit(from) | bit(to);
    if ((g.cut & ends) != 0)
        return LOSE;
    if (g.vote_held && held_vote(m))
        return HOLD;
    if ((ends & bit(P)) != 0 && (g.apart & ends) != 0)
        return LOSE;
    if ((g.frozen & ends) != 0)
        return HOLD;
    if (m->epoch > g.epoch)
        return (g.unaware & bit(to)) != 0 ? HOLD : DELIVER;
    if (g.boundary == 0 || m->epoch != g.epoch)
        return DELIVER;
    if (m->type == VSR_MSG_PREPARE_OK)
        return g.undecided && m->number >= g.boundary ? HOLD : DELIVER;
    if (m->view != 0)
        return DELIVER;
    if (m->type == VSR_MSG_PREPARE) {
        const struct vsr_prepare *prepare = m->body;
        if (m->number >= g.boundary && (g.misses & bit(to)) != 0)
            return LOSE;
        return g.silent && prepare->committed >= g.boundary ? LOSE : DELIVER;
    }
    return g.silent && m->type == VSR_MSG_COMMIT && m->number >= g.boundary
               ? LOSE
               : DELIVER;
}

/* Steps every member and the network until nothing but waiting messages is
 * left. Time stands still, so a recovery that repeats without waiting for its
 * timer never lets this return. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            if (!mem_node_alive(g.nodes[i]))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                if (mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, i, &to);
            const enum fate f = fate(m, (uint32_t)to - 1);
            if (f == LOSE)
                mem_cluster_drop(g.cluster, i);
            else if (f == HOLD || !mem_cluster_deliver(g.cluster, i))
                continue;
            progress = true;
            break;
        }
        mem_cluster_check(g.cluster);
        if (g.watched != NODES && mem_node_alive(g.nodes[g.watched]))
            CHECK(!normal(g.watched, g.epoch));
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Time passes for some members only. */
static void run(uint32_t ticks, uint32_t some)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++) {
            if ((some & bit(i)) == 0 || !mem_node_alive(g.nodes[i]))
                continue;
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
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
static void write_text(uint32_t at, uint64_t client, const char *text)
{
    const struct vsr_span span = {text, strlen(text)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(at, client, VSR_REQUEST_COMMAND, &body);
}

/* True once the client was told OK. */
static bool answered(uint32_t at, uint64_t client)
{
    for (size_t i = 0; i < mem_node_replies(g.nodes[at]); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(g.nodes[at], i, &route);
        if (route == client && reply->status == VSR_REPLY_OK)
            return true;
    }
    return false;
}

static bool holds(const struct vsr_entry *entry, const char *text)
{
    const struct vsr_span span = {text, strlen(text)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    return entry != NULL && entry->type == VSR_REQUEST_COMMAND &&
           mem_blob_equal(entry->body, &body);
}

/* The entry a member has stored, whatever its earlier runs executed. */
static const struct vsr_entry *stored(uint32_t i, uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_entry(store, mem_store_readable(store), op);
}

static bool stored_boundary(uint32_t i)
{
    const struct vsr_entry *entry = stored(i, g.boundary);
    return entry != NULL && entry->type == VSR_REQUEST_RECONFIGURE &&
           entry->epoch == g.epoch;
}

/* The primary that every reachable member is NORMAL under, or NODES. */
static uint32_t elected(void)
{
    uint32_t primary = NODES;
    const uint32_t away = g.cut | g.frozen;
    for (uint32_t i = 0; i < NODES; i++)
        if ((away & bit(i)) == 0 && status(i).state == VSR_STATE_NORMAL &&
            status(i).primary == (uint64_t)i + 1)
            primary = i;
    for (uint32_t i = 0; i < NODES && primary != NODES; i++)
        if ((away & bit(i)) == 0 && (!normal(i, status(primary).epoch) ||
                                     status(i).view != status(primary).view))
            return NODES;
    return primary;
}

static uint32_t elect(uint32_t some)
{
    for (uint32_t k = 0; k < 1000 && elected() == NODES; k++)
        run(1, some);
    const uint32_t primary = elected();
    CHECK(primary != NODES);
    return primary;
}

static void check_write(uint32_t at, uint64_t client, const char *text)
{
    write_text(at, client, text);
    run(12, UINT32_MAX);
    CHECK(answered(at, client));
}

/* A crash that loses the state, or the second one of a member that waits with
 * the boundary in its log, which leaves a durable member its disk. */
static void restart(uint32_t i, bool lose)
{
    mem_node_crash(g.nodes[i]);
    if (lose && g.mode == DISK_LOST)
        mem_node_lose_disk(g.nodes[i]);
    if (!lose)
        CHECK(stored_boundary(i) == (g.mode == DISK_LOST));
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
    run(1, bit(i));
}

/* P proposes the next epoch, of the given group. */
static void reconfigure(const struct vsr_member *group, uint32_t count,
                        uint32_t faults)
{
    const struct vsr_membership next = {status(P).epoch + 1, group, count,
                                        faults};
    submit(P, 900 + next.epoch, VSR_REQUEST_RECONFIGURE, &next);
}

/* Every member is NORMAL in the epoch and its handoff is over. */
static void start(enum mode mode, uint64_t epoch)
{
    const struct vsr_membership seed = {0, members, NODES, 2};
    memset(&g, 0, sizeof(g));
    g.mode = mode;
    g.incarnation = 900;
    g.watched = NODES;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &seed);
        o.durability = mode == REPLICATED ? VSR_REPLICATED : VSR_DURABLE;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1, UINT32_MAX);
    check_write(P, 50, "first");
    check_write(P, 51, "second");
    if (epoch == 1) {
        g.epoch = 1;
        reconfigure(members, NODES, 2);
        run(30, UINT32_MAX);
        check_write(P, 52, "third");
    }
    for (uint32_t i = 0; i < NODES; i++) {
        CHECK(normal(i, epoch) && status(i).view == 0);
        CHECK(status(i).configuration->phase == VSR_EPOCH_STEADY);
    }
    g.boundary = status(P).committed + 1;
}

/* The schedule's steps are numbered as they were found: A votes for W in the
 * next epoch, loses its state, and recovers in the old epoch, whose new primary
 * Q holds the boundary and doesn't know that P committed it. */
static void voted_in_next(enum mode mode, uint64_t epoch, bool watch,
                          bool again)
{
    start(mode, epoch);
    const uint64_t next = epoch + 1;
    const uint64_t write = g.boundary + 1;

    /* 1. P, Q and A prepare the boundary. P commits it, and only A hears. */
    g.misses = bit(C) | bit(D);
    g.unaware = bit(Q) | bit(C) | bit(D);
    g.silent = true;
    reconfigure(members, NODES, 2);
    CHECK(normal(P, next) && normal(A, next));
    CHECK(stored_boundary(Q) && normal(Q, epoch));
    CHECK(stored(C, g.boundary) == NULL && stored(D, g.boundary) == NULL);
    g.apart = bit(Q) | bit(C) | bit(D);

    /* 2. A acknowledges W. */
    g.vote_held = true;
    write_text(P, 60, "PRECIOUS");
    CHECK(holds(stored(P, write), "PRECIOUS"));
    CHECK(holds(stored(A, write), "PRECIOUS"));
    CHECK(status(P).committed == g.boundary);

    /* 3. A loses its state, and hears nothing of the next epoch. */
    g.unaware |= bit(A);
    g.apart |= bit(A);
    restart(A, true);
    CHECK(stored(A, g.boundary) == NULL);
    if (watch)
        g.watched = A;

    /* 4. Q leads view 1 of the old epoch. Its log ends in the boundary, which
     * stays undecided while A recovers from Q, C and D. */
    const uint32_t others = ~bit(P);
    g.undecided = true;
    for (uint32_t k = 0; k < 400 && !(normal(Q, epoch) && normal(C, epoch) &&
                                      normal(D, epoch) && status(Q).view == 1 &&
                                      stored_boundary(A));
         k++)
        run(1, others);
    run(30, others);
    for (uint32_t i = Q; i < NODES; i++) {
        CHECK(status(i).epoch == epoch && status(i).view == 1);
        CHECK(i == A || normal(i, epoch));
        CHECK(stored_boundary(i) && status(i).committed < g.boundary);
    }
    if (again) {
        CHECK(status(A).state == VSR_STATE_RECOVERING);
        restart(A, false);
        CHECK(status(A).state == VSR_STATE_RECOVERING);
        run(30, others);
        CHECK(status(A).state == VSR_STATE_RECOVERING);
        CHECK(status(A).epoch == epoch && stored_boundary(A));
    }

    /* 5. The boundary commits in view 1, without A when A isn't NORMAL. */
    if (watch)
        CHECK(status(A).state == VSR_STATE_RECOVERING);
    g.undecided = false;
    pump();
    CHECK(status(Q).epoch == next);
    g.unaware = 0;
    pump();
    CHECK(normal(Q, next) && normal(C, next) && normal(D, next));
    CHECK(status(A).epoch == next);
    CHECK(stored(A, write) == NULL);

    /* 6. C gets W from P and acknowledges it. With A's old vote that is a
     * quorum, and the client is told OK. */
    g.apart = bit(Q) | bit(A) | bit(D);
    run(20, bit(P) | bit(C));
    CHECK(holds(stored(C, write), "PRECIOUS"));
    CHECK(!answered(P, 60));
    for (size_t i = 0;; i++) {
        uint64_t to;
        CHECK(i < mem_cluster_messages(g.cluster));
        if (!held_vote(mem_cluster_message(g.cluster, i, &to)) || to != P + 1)
            continue;
        CHECK(mem_cluster_deliver(g.cluster, i));
        break;
    }
    pump();
    CHECK(answered(P, 60));
    CHECK(holds(mem_node_history(g.nodes[P], write), "PRECIOUS"));

    /* 7. P is gone and C is slow. A quorum of A, Q and D would not have W, and
     * another write would take its place. */
    g.cut = bit(P);
    g.vote_held = false;
    g.frozen = bit(C);
    run(300, bit(A) | bit(Q) | bit(D));
    if (elected() != NODES) {
        fprintf(stderr, "primary %u was elected without the write\n",
                elected() + 1);
        check_write(elected(), 61, "OTHER");
    }

    /* 8. C is back, and everyone who can be reached has W. */
    g.frozen = 0;
    check_write(elect(UINT32_MAX), 62, "after");
    for (uint32_t i = Q; i < NODES; i++) {
        CHECK(normal(i, next));
        CHECK(holds(stored(i, write), "PRECIOUS"));
        CHECK(holds(mem_node_history(g.nodes[i], write), "PRECIOUS"));
    }
    mem_cluster_destroy(g.cluster);
}

/* The RECONFIGURE reaches no log but P's, and A's through its recovery. */
static void discarded(enum mode mode)
{
    start(mode, 0);
    g.misses = UINT32_MAX;
    reconfigure(members, NODES, 2);
    CHECK(stored_boundary(P));
    g.watched = A;
    restart(A, true);
    run(40, UINT32_MAX);
    CHECK(status(A).state == VSR_STATE_RECOVERING && stored_boundary(A));
    for (uint32_t i = 0; i < NODES; i++)
        if (i != A)
            CHECK(normal(i, 0) && status(i).view == 0);
    CHECK(stored(Q, g.boundary) == NULL && stored(C, g.boundary) == NULL &&
          stored(D, g.boundary) == NULL);

    /* A still waits when P goes, and comes back under the next primary. */
    g.watched = NODES;
    g.cut = bit(P);
    const uint32_t primary = elect(UINT32_MAX);
    CHECK(normal(A, 0) && status(A).view > 0);
    CHECK(!stored_boundary(A));

    /* Two other members are left, so the write needs A. */
    const uint32_t spare = primary == D ? C : D;
    g.cut |= bit(spare);
    check_write(primary, 60, "after");
    CHECK(holds(stored(A, status(primary).committed), "after"));
    mem_cluster_destroy(g.cluster);
}

/* The next group leaves A out. */
static void removed(enum mode mode)
{
    const struct vsr_member group[] = {members[P], members[Q], members[C],
                                       members[D]};
    start(mode, 0);
    g.undecided = true;
    reconfigure(group, 4, 1);
    g.watched = A;
    restart(A, true);
    run(40, UINT32_MAX);
    CHECK(status(A).state == VSR_STATE_RECOVERING && stored_boundary(A));
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(status(i).epoch == 0 && status(i).committed < g.boundary);

    g.undecided = false;
    for (uint32_t k = 0; k < 400 && status(A).state != VSR_STATE_RETIRED; k++)
        run(1, UINT32_MAX);
    CHECK(status(A).state == VSR_STATE_RETIRED);
    CHECK(status(A).epoch == 1);
    g.cut = bit(A);
    check_write(elect(UINT32_MAX), 60, "after");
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
    RUN("write replicated", voted_in_next(REPLICATED, 0, false, false));
    RUN("write lost", voted_in_next(DISK_LOST, 0, false, false));
    RUN("member replicated", voted_in_next(REPLICATED, 0, true, false));
    RUN("member lost", voted_in_next(DISK_LOST, 0, true, false));
    RUN("handoff replicated", voted_in_next(REPLICATED, 1, false, false));
    RUN("handoff lost", voted_in_next(DISK_LOST, 1, false, false));
    RUN("discarded replicated", discarded(REPLICATED));
    RUN("discarded lost", discarded(DISK_LOST));
    RUN("removed replicated", removed(REPLICATED));
    RUN("removed lost", removed(DISK_LOST));
    RUN("restart replicated", voted_in_next(REPLICATED, 0, true, true));
    RUN("restart lost", voted_in_next(DISK_LOST, 0, true, true));
    return 0;
}
