#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A member whose disk sticks stands aside, and a primary whose quorum can't
 * store turns requests away.
 *
 * docs/design/decisions/stuck-disk-stands-aside.md: a member that waits for its
 * disk (VSR_WAITING_STORE, _LOAD or _ROOM) elects no one, calls and votes in no
 * view change, and as primary sends no PREPARE, COMMIT or START_VIEW, proposes
 * nothing and answers BUSY to what waits for a proposal or its commitment. A
 * primary that waits for its quorum (VSR_WAITING_QUORUM) answers BUSY and goes
 * on leading. A primary sends a peer whose entries it is loading a COMMIT the
 * peer holds (docs/design/core/replication.md "Heartbeats").
 *
 * Origin: a primary whose disk hung kept leading, so a group with two healthy
 * members answered nothing; a primary loading a lagging peer's entries sent it
 * nothing, so the peer elected.
 *
 * Three full members in the in-memory host, which holds an effect by neither
 * executing nor completing it. At every step: no member that waits for its
 * disk sends PREPARE, COMMIT, START_VIEW, START_VIEW_CHANGE or DO_VIEW_CHANGE,
 * nor is in a view above every other member's.
 *
 * - store: the primary's STOREs are held. From view_timeout_ns after the
 *   oldest it answers BUSY to the request that waits and to a new one, the
 *   others lead within 4 view timeouts of that STORE and answer. Released, it
 *   is a NORMAL backup of their view, and the views stay still.
 * - load: the same with the primary's LOAD of a client's record held; that
 *   request keeps waiting for its LOAD.
 * - backup: a backup's STOREs are held. The group answers, and no view moves,
 *   then or once they complete.
 * - every: every member's STOREs are held. Each view rises at most once,
 *   requests get BUSY, a causal read is answered at the NORMAL member, and
 *   once released writes are answered.
 * - lagging: a backup lags and the primary's LOAD of its entries is held.
 *   While the LOAD is younger than view_timeout_ns the backup gets COMMITs it
 *   holds and stays NORMAL in its view; then the others take over.
 * - quorum: both backups' STOREs are held. The primary reports QUORUM, answers
 *   BUSY, sends PREPAREs and COMMITs, and no view moves; released, it commits
 *   and answers again.
 * - dead: both backups' STOREs are held and the primary dies. They elect no
 *   one while they wait; released, their timers act and they go one view on.
 *
 * Every case runs under both durability modes. */

enum {
    NODES = 3,
    VIEW_TIMEOUT = 50, /* mem_options' view_timeout_ns. */
    FEW = 4,           /* View timeouts a group takes to form a view. */
    STILL = 10,        /* View timeouts the views are watched to stand. */
    BURST = 40         /* More requests than a log cache holds. */
};

#define NONE UINT32_MAX /* No answer. */

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint32_t held[NODES]; /* Effects of these types stay outstanding. */
    uint32_t cut;         /* Members that no message reaches. */
    bool still;           /* Every view stays at views[]. */
    uint64_t views[NODES];
    uint32_t lagging; /* Whose COMMITs from member 1 are counted, or NODES. */
    uint64_t commits; /* Those COMMITs, each holding a number it holds. */
    uint64_t heartbeats; /* PREPAREs and COMMITs member 1 sent. */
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

static bool alive(uint32_t i)
{
    return mem_node_alive(g.nodes[i]);
}

static bool aside(uint32_t i)
{
    return (status(i).waiting &
            (VSR_WAITING_STORE | VSR_WAITING_LOAD | VSR_WAITING_ROOM)) != 0;
}

static const struct vsr_entry *stored(uint32_t i, uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_entry(store, mem_store_readable(store), op);
}

/* What a message tells of its sender. Messages are delivered before the next
 * TIME, so a sender that waits now waited when it sent. */
static void watch(const struct vsr_message *m, uint64_t to)
{
    const uint32_t from = (uint32_t)m->from - 1;
    const bool leads = m->type == VSR_MSG_PREPARE ||
                       m->type == VSR_MSG_COMMIT ||
                       m->type == VSR_MSG_START_VIEW;
    if (aside(from))
        CHECK(!leads && m->type != VSR_MSG_START_VIEW_CHANGE &&
              m->type != VSR_MSG_DO_VIEW_CHANGE);
    if (from == 0 && (m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT))
        g.heartbeats++;
    if (from == 0 && to - 1 == g.lagging && m->type == VSR_MSG_COMMIT) {
        CHECK(m->number == 0 || stored(g.lagging, m->number) != NULL);
        g.commits++;
    }
}

static bool complete_one(uint32_t i)
{
    for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
        if ((g.held[i] & bit(mem_node_effect(g.nodes[i], j)->type)) != 0)
            continue;
        if (mem_node_complete(g.nodes[i], j, VSR_IO_OK))
            return true;
    }
    return false;
}

static bool outstanding(uint32_t i, uint32_t type)
{
    for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++)
        if (mem_node_effect(g.nodes[i], j)->type == type)
            return true;
    return false;
}

/* Steps every member and the network until nothing is left. Time stands
 * still. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            if (!alive(i))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            CHECK(s.result == VSR_OK || s.result == VSR_AGAIN);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            progress |= complete_one(i);
        }
        for (size_t k = 0; k < mem_cluster_messages(g.cluster); k++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, k, &to);
            if ((g.cut & bit((uint32_t)to - 1)) != 0 ||
                !alive((uint32_t)to - 1)) {
                mem_cluster_drop(g.cluster, k);
            } else {
                watch(m, to);
                if (!mem_cluster_deliver(g.cluster, k))
                    continue;
            }
            progress = true;
            break;
        }
        if (!progress)
            return;
    }
    CHECK(false);
}

static void run(uint64_t ticks)
{
    for (uint64_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++) {
            uint32_t tries = 0;
            if (!alive(i))
                continue;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
        uint64_t highest[NODES] = {0};
        for (uint32_t i = 0; i < NODES; i++)
            for (uint32_t j = 0; j < NODES; j++)
                if (j != i && alive(j) && status(j).view > highest[i])
                    highest[i] = status(j).view;
        for (uint32_t i = 0; i < NODES; i++) {
            if (!alive(i))
                continue;
            CHECK(!aside(i) || status(i).view <= highest[i]);
            CHECK(!g.still || status(i).view == g.views[i]);
        }
        if (g.now % 64 == 0)
            mem_cluster_check(g.cluster);
    }
}

static uint64_t submit(uint32_t at, uint64_t client, uint64_t number)
{
    const char *text = "stuck";
    struct vsr_span span = {text, strlen(text)};
    struct vsr_blob body = {&span, span.size, 1, 0};
    struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const uint64_t route = client * 1000 + number;
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    CHECK(mem_node_event(g.nodes[at], &event).consumed == 1);
    pump();
    return route;
}

/* The status the route was last answered with, or NONE. */
static uint32_t answer(uint32_t at, uint64_t route)
{
    for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
        uint64_t answered;
        const struct vsr_reply *reply =
            mem_node_reply(g.nodes[at], i - 1, &answered);
        if (answered == route)
            return reply->status;
    }
    return NONE;
}

/* The answer a request gets within a few view timeouts, or NONE. */
static uint32_t request(uint32_t at, uint64_t client, uint64_t number)
{
    const uint64_t route = submit(at, client, number);
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT; k++) {
        if (answer(at, route) != NONE)
            return answer(at, route);
        run(1);
    }
    return NONE;
}

/* The member that leads its view with every member of `members` NORMAL in
 * it, or NODES. */
static uint32_t together(uint32_t members)
{
    for (uint32_t p = 0; p < NODES; p++) {
        if ((members & bit(p)) == 0 || status(p).primary != (uint64_t)p + 1)
            continue;
        bool all = true;
        for (uint32_t i = 0; i < NODES; i++)
            if ((members & bit(i)) != 0 &&
                (status(i).state != VSR_STATE_NORMAL ||
                 status(i).view != status(p).view))
                all = false;
        if (all)
            return p;
    }
    return NODES;
}

/* Runs until `members` are together, by `until` at the latest. */
static uint32_t gather(uint32_t members, uint64_t until)
{
    while (together(members) == NODES) {
        CHECK(g.now < until);
        run(1);
    }
    return together(members);
}

/* The views stand for STILL view timeouts, with every member together. */
static void stand(uint32_t primary)
{
    for (uint32_t i = 0; i < NODES; i++)
        g.views[i] = status(i).view;
    g.still = true;
    run(STILL * VIEW_TIMEOUT);
    g.still = false;
    CHECK(together(bit(NODES) - 1) == primary);
}

static void start(uint32_t durability)
{
    static struct vsr_member members[NODES];
    static struct vsr_membership membership;
    for (uint32_t i = 0; i < NODES; i++)
        members[i] = (struct vsr_member){(uint64_t)i + 1, VSR_MEMBER_FULL, 0};
    membership = (struct vsr_membership){0, members, NODES, 1};
    memset(&g, 0, sizeof(g));
    g.lagging = NODES;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    for (uint64_t k = 1; k <= 4; k++)
        CHECK(request(0, 50, k) == VSR_REPLY_OK);
    run(12);
    CHECK(together(bit(NODES) - 1) == 0 && status(0).view == 0);
}

static void finish(void)
{
    mem_cluster_check(g.cluster);
    mem_cluster_destroy(g.cluster);
}

/* The primary's effects of `type`, STORE or LOAD, are held from its next
 * request on. */
static void primary_stuck(uint32_t durability, uint32_t type)
{
    start(durability);
    g.held[0] = bit(type);
    const uint64_t t = g.now;
    const uint64_t waiting = submit(0, 60, 1);
    CHECK(outstanding(0, type));
    while (!aside(0)) {
        CHECK(g.now < t + VIEW_TIMEOUT && answer(0, waiting) == NONE);
        run(1);
    }
    CHECK(g.now == t + VIEW_TIMEOUT);
    /* A request whose LOAD is out keeps waiting for it. */
    CHECK(answer(0, waiting) == (type == VSR_OP_STORE ? VSR_REPLY_BUSY : NONE));
    CHECK(answer(0, submit(0, 61, 1)) == VSR_REPLY_BUSY);
    const uint32_t primary =
        gather(bit(1) | bit(2), t + FEW * VIEW_TIMEOUT + 1);
    CHECK(primary != 0 && aside(0));
    CHECK(request(primary, 62, 1) == VSR_REPLY_OK);
    CHECK(aside(0));

    g.held[0] = 0;
    pump();
    CHECK(!aside(0));
    CHECK(gather(bit(NODES) - 1, g.now + FEW * VIEW_TIMEOUT) == primary);
    stand(primary);
    CHECK(request(primary, 63, 1) == VSR_REPLY_OK);
    finish();
}

/* A backup's STOREs are held while the group goes on. */
static void backup_stuck(uint32_t durability)
{
    start(durability);
    const uint64_t t = g.now;
    g.held[1] = bit(VSR_OP_STORE);
    for (uint32_t i = 0; i < NODES; i++)
        g.views[i] = status(i).view;
    g.still = true;
    for (uint64_t k = 1; g.now < t + FEW * VIEW_TIMEOUT; k++) {
        CHECK(request(0, 70, k) == VSR_REPLY_OK);
        run(5);
    }
    CHECK(aside(1) && status(1).state == VSR_STATE_NORMAL);
    g.held[1] = 0;
    g.still = false;
    stand(0);
    CHECK(status(1).committed == status(0).committed);
    finish();
}

/* Every member's STOREs are held from the primary's next request on. */
static void every_stuck(uint32_t durability)
{
    uint64_t views[NODES];
    start(durability);
    for (uint32_t i = 0; i < NODES; i++) {
        views[i] = status(i).view;
        g.held[i] = bit(VSR_OP_STORE);
    }
    const uint64_t waiting = submit(0, 60, 1);
    for (uint32_t k = 0; k < 2 * FEW * VIEW_TIMEOUT; k++) {
        run(1);
        for (uint32_t i = 0; i < NODES; i++)
            CHECK(status(i).view <= views[i] + 1);
    }
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(aside(i));
    CHECK(answer(0, waiting) == VSR_REPLY_BUSY);
    /* Member 2 leads the view it calls, and is not NORMAL in it. */
    CHECK(answer(0, submit(0, 61, 1)) == VSR_REPLY_BUSY);
    CHECK(answer(1, submit(1, 62, 1)) == VSR_REPLY_BUSY);
    /* A causal read is answered where a member is NORMAL. */
    uint32_t normal = NODES;
    for (uint32_t i = 0; i < NODES; i++)
        if (status(i).state == VSR_STATE_NORMAL)
            normal = i;
    CHECK(normal != NODES);
    const struct vsr_read_barrier barrier = {
        status(normal).applied, VSR_NO_DEADLINE, VSR_READ_CAUSAL, 0};
    const struct vsr_event read = {VSR_EVENT_READ, 0, 900, &barrier, 1};
    const size_t reads = mem_node_reads(g.nodes[normal]);
    CHECK(mem_node_event(g.nodes[normal], &read).consumed == 1);
    pump();
    CHECK(mem_node_reads(g.nodes[normal]) == reads + 1 &&
          mem_node_read(g.nodes[normal], reads)->cookie == 900);

    for (uint32_t i = 0; i < NODES; i++)
        g.held[i] = 0;
    const uint32_t primary = gather(bit(NODES) - 1, g.now + FEW * VIEW_TIMEOUT);
    CHECK(request(primary, 63, 1) == VSR_REPLY_OK);
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(status(i).view <= views[i] + 1);
    finish();
}

/* Member 3 lags, and the primary's LOAD of its entries is held. */
static void lagging(uint32_t durability)
{
    enum { LAG = 2 };
    start(durability);
    /* The primary commits more than its cache holds while time stands still,
     * so member 3 lags without electing. */
    g.cut = bit(LAG);
    for (uint64_t k = 0; k < BURST; k++)
        CHECK(answer(0, submit(0, 100 + k, 1)) == VSR_REPLY_OK);
    g.held[0] = bit(VSR_OP_LOAD);
    for (uint32_t k = 0; !outstanding(0, VSR_OP_LOAD); k++) {
        CHECK(k < VIEW_TIMEOUT / 2);
        run(1);
    }
    const uint64_t t = g.now;
    CHECK(stored(LAG, status(0).committed) == NULL);
    g.cut = 0;
    g.lagging = LAG;
    while (g.now < t + VIEW_TIMEOUT - 1) {
        run(1);
        CHECK(!aside(0));
        CHECK(status(LAG).state == VSR_STATE_NORMAL && status(LAG).view == 0);
    }
    CHECK(g.commits > 0);
    const uint32_t primary =
        gather(bit(1) | bit(LAG), t + FEW * VIEW_TIMEOUT + 1);
    CHECK(primary != 0 && aside(0));
    CHECK(request(primary, 200, 1) == VSR_REPLY_OK);
    g.lagging = NODES;
    g.held[0] = 0;
    CHECK(gather(bit(NODES) - 1, g.now + FEW * VIEW_TIMEOUT) == primary);
    stand(primary);
    finish();
}

/* Both backups' STOREs are held from the primary's next request on. */
static void quorum(uint32_t durability)
{
    start(durability);
    g.held[1] = g.held[2] = bit(VSR_OP_STORE);
    for (uint32_t i = 0; i < NODES; i++)
        g.views[i] = status(i).view;
    g.still = true;
    const uint64_t t = g.now;
    const uint64_t waiting = submit(0, 60, 1);
    while ((status(0).waiting & VSR_WAITING_QUORUM) == 0) {
        CHECK(g.now < t + 2 * VIEW_TIMEOUT && answer(0, waiting) == NONE);
        run(1);
    }
    CHECK(!aside(0));
    CHECK(answer(0, waiting) == VSR_REPLY_BUSY);
    CHECK(answer(0, submit(0, 61, 1)) == VSR_REPLY_BUSY);
    const uint64_t heartbeats = g.heartbeats;
    run(2 * VIEW_TIMEOUT);
    CHECK(g.heartbeats > heartbeats);
    CHECK((status(0).waiting & VSR_WAITING_QUORUM) != 0);
    CHECK(aside(1) && aside(2));

    const uint64_t committed = status(0).committed;
    g.held[1] = g.held[2] = 0;
    pump();
    CHECK(status(0).committed > committed && status(0).waiting == 0);
    CHECK(request(0, 60, 1) == VSR_REPLY_OK);
    CHECK(request(0, 61, 1) == VSR_REPLY_OK);
    g.still = false;
    stand(0);
    finish();
}

/* Both backups' STOREs are held, and the primary dies. */
static void dead(uint32_t durability)
{
    start(durability);
    g.held[1] = g.held[2] = bit(VSR_OP_STORE);
    (void)submit(0, 60, 1);
    while (!aside(1) || !aside(2))
        run(1);
    mem_node_crash(g.nodes[0]);
    for (uint32_t i = 1; i < NODES; i++)
        g.views[i] = status(i).view;
    g.views[0] = 0;
    g.still = true;
    run(FEW * VIEW_TIMEOUT);
    g.still = false;
    g.held[1] = g.held[2] = 0;
    const uint32_t primary =
        gather(bit(1) | bit(2), g.now + FEW * VIEW_TIMEOUT);
    CHECK(status(primary).view == g.views[primary] + 1);
    CHECK(request(primary, 61, 1) == VSR_REPLY_OK);
    finish();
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
        RUN("store", primary_stuck(modes[m], VSR_OP_STORE));
        RUN("load", primary_stuck(modes[m], VSR_OP_LOAD));
        RUN("backup", backup_stuck(modes[m]));
        RUN("every", every_stuck(modes[m]));
        RUN("lagging", lagging(modes[m]));
        RUN("quorum", quorum(modes[m]));
        RUN("dead", dead(modes[m]));
    }
    return 0;
}
