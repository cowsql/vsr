#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A replicated-mode member that stored a view its group never entered recovers
 * from the group's lower view, and not before q members have answered from it.
 *
 * docs/design/decisions/recovery-takes-the-told-view.md; docs/design/core/
 * recovery.md "Recovery"; docs/protocol.md "Messages from before a crash".
 *
 * Origin: seeds 29 and 79 of tests/fuzzy/iocluster, 200 actions, profile 268. A
 * member was cut off, called the next view alone, stored it and crashed. It then
 * refused every answer from its group, at each start.
 *
 * - called_alone: that schedule, with three members and five. The member is
 *   NORMAL in the group's view, nobody else changes view, and a request is
 *   answered.
 * - too_few: while one answer short of q arrives, the member keeps the view it
 *   stored, across another crash too.
 * - below_normal: an answer from below the member's last normal view, by a
 *   primary that doesn't know it was replaced, is not counted.
 * - views_mixed: an answer from a lower view is counted, then one from a higher
 *   view comes. The round starts again with a new nonce, and the two answers
 *   don't make a quorum. */

enum {
    MAX = 5,
    VIEW_TIMEOUT = 50, /* mem_options' view_timeout_ns. */
    FEW = 4            /* View timeouts anything here takes. */
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[MAX];
    uint32_t count;
    uint64_t now;
    uint64_t incarnation;
    uint32_t apart[MAX]; /* Members that no message of this one reaches. */
    uint32_t mute;       /* Members whose RECOVERY_RESPONSE is lost. */
    uint32_t unled;      /* Members that nothing of a primary reaches. */
    struct vsr_nonce asked[MAX]; /* What each member's last RECOVERY carried. */
    uint32_t answered[MAX];      /* Members whose answer reached this one. */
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

static const struct vsr_hard_state *hard(uint32_t i)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return &mem_store_recovered(store, mem_store_readable(store))->hard;
}

static bool lost(const struct vsr_message *m, uint32_t to)
{
    const uint32_t from = (uint32_t)m->from - 1;
    if ((g.apart[from] & bit(to)) != 0 || !mem_node_alive(g.nodes[to]))
        return true;
    if (m->type == VSR_MSG_RECOVERY_RESPONSE)
        return (g.mute & bit(from)) != 0;
    return (g.unled & bit(to)) != 0 &&
           (m->type == VSR_MSG_START_VIEW || m->type == VSR_MSG_PREPARE ||
            m->type == VSR_MSG_COMMIT);
}

/* Delivers or loses one message; false when none can move. */
static bool carry(void)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
        const uint32_t from = (uint32_t)m->from - 1;
        const uint32_t target = (uint32_t)to - 1;
        const uint32_t type = m->type;
        if (type == VSR_MSG_RECOVERY)
            g.asked[from] = ((const struct vsr_recovery *)m->body)->nonce;
        if (lost(m, target)) {
            mem_cluster_drop(g.cluster, i);
            return true;
        }
        if (mem_cluster_deliver(g.cluster, i)) {
            if (type == VSR_MSG_RECOVERY_RESPONSE)
                g.answered[target] |= bit(from);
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
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                if (mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        progress |= carry();
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < g.count; i++) {
            uint32_t tries = 0;
            if (!mem_node_alive(g.nodes[i]))
                continue;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

/* True once the client is told OK. */
static bool request(uint32_t at, uint64_t client, uint64_t number)
{
    struct vsr_span span = {"write", 5};
    struct vsr_blob body = {&span, span.size, 1, 0};
    const uint64_t route = client * 1000 + number;
    struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    (void)mem_node_event(g.nodes[at], &event);
    pump();
    run(12);
    for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
        uint64_t to;
        const struct vsr_reply *reply = mem_node_reply(g.nodes[at], i - 1, &to);
        if (to == route)
            return reply->status == VSR_REPLY_OK;
    }
    return false;
}

static void start(uint32_t count)
{
    static const struct vsr_member members[MAX] = {{1, VSR_MEMBER_FULL, 0},
                                                   {2, VSR_MEMBER_FULL, 0},
                                                   {3, VSR_MEMBER_FULL, 0},
                                                   {4, VSR_MEMBER_FULL, 0},
                                                   {5, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership membership = {0, members, count,
                                              (count - 1) / 2};
    memset(&g, 0, sizeof(g));
    g.count = count;
    g.incarnation = 900;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = VSR_REPLICATED;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    for (uint64_t k = 1; k <= 4; k++)
        CHECK(request(0, 50, k));
}

/* No message passes between the two from now on. */
static void part(uint32_t a, uint32_t b)
{
    g.apart[a] |= bit(b);
    g.apart[b] |= bit(a);
}

static void heal(void)
{
    memset(g.apart, 0, sizeof(g.apart));
    g.mute = 0;
    g.unled = 0;
}

/* Crashes a member whose writes the system has flushed, so its store keeps what
 * it last stored. */
static void crash(uint32_t i)
{
    mem_node_flush(g.nodes[i]);
    mem_node_crash(g.nodes[i]);
}

static void restart(uint32_t i)
{
    g.answered[i] = 0;
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
}

static void run_until_normal(uint32_t i)
{
    for (uint32_t k = 0;
         k < FEW * VIEW_TIMEOUT && status(i).state != VSR_STATE_NORMAL; k++)
        run(1);
    CHECK(status(i).state == VSR_STATE_NORMAL);
}

/* A member is cut off until it has called view 1 and stored it, and crashes.
 * Then the network is whole again. */
static void call_alone(uint32_t away)
{
    for (uint32_t i = 0; i < g.count; i++)
        if (i != away)
            part(away, i);
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT && status(away).view == 0; k++)
        run(1);
    CHECK(status(away).state == VSR_STATE_VIEW_CHANGE);
    CHECK(hard(away)->view == 1 && hard(away)->last_normal_view == 0);
    crash(away);
    heal();
}

/* The member is NORMAL in view 0, which no other member has left, and the group
 * serves. */
static void check_back(uint32_t away)
{
    run_until_normal(away);
    for (uint32_t i = 0; i < g.count; i++)
        CHECK(status(i).state == VSR_STATE_NORMAL && status(i).view == 0);
    CHECK(hard(away)->view == 0);
    CHECK(request(0, 70, 1));
    CHECK(status(away).committed == status(0).committed);
}

static void called_alone(uint32_t count, uint32_t away)
{
    start(count);
    call_alone(away);
    CHECK(request(0, 60, 1));
    restart(away);
    check_back(away);
    mem_cluster_destroy(g.cluster);
}

/* The answers of `mute` are lost, which leaves one fewer than q. */
static void too_few(uint32_t count, uint32_t away, uint32_t mute)
{
    const uint32_t heard = (bit(count) - 1) & ~(mute | bit(away));
    start(count);
    call_alone(away);
    g.mute = mute;
    for (uint32_t k = 0; k < 2; k++) {
        restart(away);
        for (uint32_t ticks = 0; ticks < FEW * VIEW_TIMEOUT; ticks++) {
            run(1);
            CHECK(status(away).state == VSR_STATE_RECOVERING);
            CHECK(hard(away)->view == 1);
        }
        CHECK(g.answered[away] == heard);
        crash(away);
    }
    heal();
    restart(away);
    check_back(away);
    mem_cluster_destroy(g.cluster);
}

enum { OLD, NEW, AWAY }; /* The primaries of views 0 and 1, and a backup. */

/* NEW leads view 1, AWAY has crashed, and OLD still leads view 0, which it can't
 * learn is over: it hears from AWAY alone. */
static void leave_old_behind(bool normal)
{
    start(3);
    part(OLD, NEW);
    part(OLD, AWAY);
    g.unled = normal ? 0 : bit(AWAY);
    run_until_normal(OLD);
    for (uint32_t k = 0;
         k < FEW * VIEW_TIMEOUT &&
         (status(NEW).view != 1 || status(NEW).state != VSR_STATE_NORMAL ||
          (normal && status(AWAY).state != VSR_STATE_NORMAL));
         k++)
        run(1);
    CHECK(status(OLD).state == VSR_STATE_NORMAL && status(OLD).view == 0);
    CHECK(status(NEW).state == VSR_STATE_NORMAL && status(NEW).view == 1);
    CHECK(hard(AWAY)->view == 1);
    CHECK(hard(AWAY)->last_normal_view == (normal ? 1 : 0));
    crash(AWAY);
    heal();
    part(OLD, NEW);
}

/* AWAY starts again and is answered by OLD, then by NEW too. Returns whether
 * the second answer made it ask with a new nonce. */
static bool ask_both(void)
{
    g.mute = bit(NEW);
    restart(AWAY);
    run(VIEW_TIMEOUT);
    CHECK(g.answered[AWAY] == bit(OLD));
    const struct vsr_nonce first = g.asked[AWAY];
    g.mute = 0;
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT; k++) {
        run(1);
        CHECK(status(AWAY).state == VSR_STATE_RECOVERING);
        CHECK(hard(AWAY)->view == 1);
    }
    CHECK(g.answered[AWAY] == (bit(OLD) | bit(NEW)));
    const struct vsr_nonce last = g.asked[AWAY];
    CHECK(status(OLD).view == 0 && status(NEW).view == 1);
    return memcmp(&first, &last, sizeof(first)) != 0;
}

/* OLD learns of view 1, and AWAY then has its quorum there. */
static void check_moved(void)
{
    heal();
    run_until_normal(AWAY);
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT && status(OLD).view != 1; k++)
        run(1);
    run_until_normal(OLD);
    for (uint32_t i = 0; i < g.count; i++)
        CHECK(status(i).state == VSR_STATE_NORMAL && status(i).view == 1);
    CHECK(request(NEW, 70, 1));
    mem_cluster_destroy(g.cluster);
}

/* AWAY was NORMAL in view 1, so OLD's answer from view 0 leaves nothing that
 * NEW's could raise. */
static void below_normal(void)
{
    leave_old_behind(true);
    CHECK(!ask_both());
    check_moved();
}

/* AWAY voted in view 1 and never heard that it began, so OLD's answer counts
 * until NEW's comes. */
static void views_mixed(void)
{
    leave_old_behind(false);
    CHECK(ask_both());
    check_moved();
}

int main(int argc, char **argv)
{
    /* With an argument, only the cases whose name starts with it. */
    const char *only = argc > 1 ? argv[1] : "";
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (strncmp(name, only, strlen(only)) == 0) {                          \
            printf("%s\n", #call);                                             \
            (void)fflush(stdout);                                              \
            call;                                                              \
        }                                                                      \
    } while (0)
    RUN("called_alone", called_alone(3, 2));
    RUN("called_alone", called_alone(3, 1));
    RUN("called_alone", called_alone(5, 4));
    RUN("too_few", too_few(3, 2, bit(0)));
    RUN("too_few", too_few(3, 2, bit(1)));
    RUN("too_few", too_few(5, 4, bit(0) | bit(1)));
    RUN("too_few", too_few(5, 4, bit(2) | bit(3)));
    RUN("below_normal", below_normal());
    RUN("views_mixed", views_mixed());
    return 0;
}
