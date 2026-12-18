#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A member raises its view by a timeout only once a quorum, itself among them,
 * has called for the view it is in.
 *
 * docs/design/decisions/view-called-by-quorum.md; docs/design/core/transition.md
 * "The view-change round": a view round arms its election timer at its q-th
 * START_VIEW_CHANGE, its own among them, and not before.
 *
 * Origin: a member cut off from its group went to the next view at each view
 * timeout and stored a hard state each time; with entries nobody committed,
 * those records filled its log, and its return removed a healthy primary.
 *
 * - cut_off: a member that holds an entry nobody committed, a backup or the
 *   primary, is cut off for 5,000 view timeouts. It goes at most one view on,
 *   stores at most STORES times, never fails, and no TIME step reports a
 *   deadline that has passed. Healed, it is NORMAL in the group's view within
 *   a few view timeouts, and the others changed views at most once since.
 * - called_late: a member entered a view whose primary is dead long before the
 *   quorum calls for it. The round moves to the next view view_timeout_ns after
 *   its q-th call, not at once.
 * - witness: two full members and a witness, the called view's primary dead.
 *   The live full member and the witness go on to a view the full member leads.
 * - alone: a group of one is its own quorum and changes views as before.
 *
 * Every case runs under both durability modes. */

enum {
    MAX = 3,
    VIEW_TIMEOUT = 50, /* mem_options' view_timeout_ns. */
    AWAY = 5000,       /* View timeouts a member is cut off. */
    STORES = 4,        /* That it may store in that time. */
    FEW = 3,           /* View timeouts it takes to come back. */
    /* While it is away, TIME comes this often: a heartbeat then reaches each
     * backup that hears its primary before its timer runs out. */
    STRIDE = VIEW_TIMEOUT / 2
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[MAX];
    uint32_t count;
    uint64_t now;
    uint64_t incarnation;
    uint32_t cut;     /* Members that no message reaches or leaves. */
    bool mute;        /* No PREPARE_OK arrives. */
    uint32_t watched; /* Each TIME it takes has a later deadline; MAX: none. */
    uint64_t stores[MAX]; /* STOREs each member has completed. */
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

static bool lost(const struct vsr_message *m, uint64_t to)
{
    const uint32_t ends = bit((uint32_t)m->from - 1) | bit((uint32_t)to - 1);
    return (g.cut & ends) != 0 || !mem_node_alive(g.nodes[to - 1]) ||
           (g.mute && m->type == VSR_MSG_PREPARE_OK);
}

/* Completes one effect of a member, and counts it if it is a STORE. */
static bool complete_one(uint32_t i)
{
    for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
        const bool store = mem_node_effect(g.nodes[i], j)->type == VSR_OP_STORE;
        if (mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
            g.stores[i] += store ? 1 : 0;
            return true;
        }
    }
    return false;
}

/* Steps every member and the network until nothing is left. Time stands
 * still. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < g.count; i++) {
            if (!mem_node_alive(g.nodes[i]))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            progress |= complete_one(i);
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, i, &to);
            if (lost(m, to))
                mem_cluster_drop(g.cluster, i);
            else if (!mem_cluster_deliver(g.cluster, i))
                continue;
            progress = true;
            break;
        }
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Gives each live member TIME every `stride` ticks, `ticks` of them in all. */
static void run_by(uint64_t ticks, uint64_t stride)
{
    for (uint64_t k = 0; k < ticks; k += stride) {
        g.now += stride;
        for (uint32_t i = 0; i < g.count; i++) {
            if (!mem_node_alive(g.nodes[i]))
                continue;
            struct mem_step step;
            uint32_t tries = 0;
            while ((step = mem_node_time(g.nodes[i], g.now)).consumed == 0)
                CHECK(++tries < 1000);
            if (i == g.watched)
                CHECK(step.result == VSR_OK && step.deadline > g.now);
            (void)status(i);
        }
        pump();
        if (g.now % 64 < stride)
            mem_cluster_check(g.cluster);
    }
}

static void run(uint64_t ticks)
{
    run_by(ticks, 1);
}

static void submit(uint32_t at, uint64_t client, uint64_t number,
                   const char *text)
{
    struct vsr_span span = {text, strlen(text)};
    struct vsr_blob body = {&span, span.size, 1, 0};
    struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, client * 1000 + number, &rq,
                              1};
    (void)mem_node_event(g.nodes[at], &event);
    pump();
}

/* True once the client is told OK, within a few view timeouts. */
static bool request(uint32_t at, uint64_t client, uint64_t number,
                    const char *text)
{
    const uint64_t route = client * 1000 + number;
    submit(at, client, number, text);
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT; k++) {
        for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
            uint64_t answered;
            const struct vsr_reply *reply =
                mem_node_reply(g.nodes[at], i - 1, &answered);
            if (answered == route)
                return reply->status == VSR_REPLY_OK;
        }
        run(1);
    }
    return false;
}

static void start(uint32_t count, uint32_t durability, uint32_t witnesses)
{
    static struct vsr_member members[MAX];
    static struct vsr_membership membership;
    for (uint32_t i = 0; i < count; i++)
        members[i] = (struct vsr_member){
            (uint64_t)i + 1,
            i + witnesses >= count ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL, 0};
    membership = (struct vsr_membership){0, members, count, (count - 1) / 2};
    memset(&g, 0, sizeof(g));
    g.count = count;
    g.watched = MAX;
    g.incarnation = 900;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    for (uint64_t k = 1; k <= 4; k++)
        CHECK(request(0, 50, k, "first"));
    run(12);
}

/* The member that leads its view, with every other live member NORMAL in it,
 * or MAX. */
static uint32_t together(void)
{
    uint32_t primary = MAX;
    for (uint32_t i = 0; i < g.count; i++)
        if (mem_node_alive(g.nodes[i]) && status(i).primary == (uint64_t)i + 1)
            primary = i;
    if (primary == MAX)
        return MAX;
    for (uint32_t i = 0; i < g.count; i++)
        if (mem_node_alive(g.nodes[i]) &&
            (status(i).state != VSR_STATE_NORMAL ||
             status(i).view != status(primary).view))
            return MAX;
    return primary;
}

/* Runs until the live members are together, for a few view timeouts at most. */
static uint32_t gather(void)
{
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT && together() == MAX; k++)
        run(1);
    CHECK(together() != MAX);
    return together();
}

static const struct vsr_entry *stored(uint32_t i, uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_entry(store, mem_store_readable(store), op);
}

/* Member `away`, the primary of view 0 or a backup, holds an entry nobody
 * committed and is cut off. */
static void cut_off(uint32_t durability, uint32_t away)
{
    uint64_t views[MAX];
    start(MAX, durability, 0);
    const uint64_t view = status(away).view;
    CHECK(status(away).state == VSR_STATE_NORMAL);
    g.mute = true;
    submit(0, 60, 1, "OPEN");
    run(2);
    const uint64_t open = status(away).committed + 1;
    CHECK(stored(away, open) != NULL);

    g.cut = bit(away);
    g.mute = false;
    g.watched = away;
    const uint64_t stores = g.stores[away];
    run_by((uint64_t)AWAY * VIEW_TIMEOUT, STRIDE);
    /* A backup goes to the next view at its timeout, and a primary has no
     * timer that moves it. */
    const struct vsr_status cut = status(away);
    CHECK(cut.view == (away == 0 ? view : view + 1));
    CHECK(g.stores[away] - stores <= STORES);
    CHECK(cut.committed < open);

    for (uint32_t i = 0; i < MAX; i++)
        views[i] = status(i).view;
    g.cut = 0;
    g.watched = MAX;
    const uint32_t primary = gather();
    for (uint32_t i = 0; i < MAX; i++)
        CHECK(i == away || status(i).view <= views[i] + 1);
    CHECK(request(primary, 70, 1, "AFTER"));
    run(12);
    CHECK(status(away).committed > open && stored(away, open) != NULL);
    mem_cluster_destroy(g.cluster);
}

/* Member LATE entered view 1 long before OLD called for it, and DEAD, which
 * leads it, is down. */
static void called_late(uint32_t durability)
{
    enum { OLD, DEAD, LATE };
    start(MAX, durability, 0);
    mem_node_crash(g.nodes[DEAD]);
    g.cut = bit(LATE);
    run(10 * VIEW_TIMEOUT);
    CHECK(status(LATE).view == 1 &&
          status(LATE).state == VSR_STATE_VIEW_CHANGE);
    CHECK(status(OLD).view == 0 && status(OLD).state == VSR_STATE_NORMAL);

    /* OLD enters the view at LATE's call, and LATE holds OLD's call in the
     * same step: each holds q calls from then on. */
    g.cut = 0;
    for (uint32_t k = 0; status(OLD).view == 0; k++) {
        CHECK(k < VIEW_TIMEOUT);
        run(1);
    }
    CHECK(status(OLD).view == 1 && status(LATE).view == 1);
    run(VIEW_TIMEOUT - 1);
    CHECK(status(OLD).view == 1 && status(LATE).view == 1);
    run(1);
    CHECK(status(LATE).view == 2 || status(OLD).view == 2);
    CHECK(gather() == LATE && status(LATE).view == 2);
    CHECK(request(LATE, 70, 1, "AFTER"));
    mem_cluster_destroy(g.cluster);
}

/* FULL and DEAD are full members, WITNESS is not; DEAD leads view 1, FULL
 * views 0 and 2. */
static void witness(uint32_t durability)
{
    enum { FULL, DEAD, WITNESS };
    start(MAX, durability, 1);
    mem_node_crash(g.nodes[DEAD]);
    g.cut = bit(WITNESS);
    run(4 * VIEW_TIMEOUT);
    CHECK(status(WITNESS).view == 1);
    CHECK(status(FULL).view == 0 && status(FULL).state == VSR_STATE_NORMAL);
    g.cut = 0;
    CHECK(gather() == FULL && status(FULL).view == 2);
    CHECK(request(FULL, 70, 1, "AFTER"));
    mem_cluster_destroy(g.cluster);
}

/* A group of one restarts and serves. */
static void alone(uint32_t durability)
{
    start(1, durability, 0);
    for (uint32_t k = 0; k < 3; k++) {
        mem_node_crash(g.nodes[0]);
        CHECK(mem_node_restart(g.nodes[0],
                               (struct vsr_id){++g.incarnation, 1}) == VSR_OK);
        CHECK(gather() == 0);
        CHECK(request(0, 70, (uint64_t)k + 1, "AFTER"));
    }
    mem_cluster_destroy(g.cluster);
}

int main(int argc, char **argv)
{
    static const uint32_t modes[] = {VSR_DURABLE, VSR_REPLICATED};
    /* With an argument, only the cases whose name starts with it. */
    const char *only = argc > 1 ? argv[1] : "";
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (strncmp(name, only, strlen(only)) == 0) {                          \
            printf("%s %s\n", name, m == 0 ? "durable" : "replicated");        \
            (void)fflush(stdout);                                              \
            call;                                                              \
        }                                                                      \
    } while (0)
    for (uint32_t m = 0; m < 2; m++) {
        RUN("backup", cut_off(modes[m], 1));
        RUN("primary", cut_off(modes[m], 0));
        RUN("late", called_late(modes[m]));
        RUN("witness", witness(modes[m]));
        if (modes[m] == VSR_DURABLE)
            RUN("alone", alone(modes[m]));
    }
    return 0;
}
