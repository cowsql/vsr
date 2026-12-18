#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A call for the view a member is catching up in leaves its catch-up alone:
 * that view has a primary already.
 *
 * docs/design/core/transition.md "The view-change round", Receiving:
 * START_VIEW_CHANGE.
 *
 * Origin: seeds 124504 (profile 12) and 4492 (profile 221) of
 * tests/fuzzy/cluster. Members that lagged behind a healthy primary called for
 * its view, and each call ended another's catch-up before the primary's answer
 * arrived, for ever. Those seeds now pass with the defect put back, so they
 * no longer prove the rule; this test does.
 *
 * Five members. The primary of view 0 dies and NEXT leads view 1, but its
 * START_VIEW to CALLER and KEEPER is lost. CALLER goes on calling for view 1.
 * KEEPER hears a COMMIT and asks NEXT for its state.
 *
 * - kept: CALLER's call reaches KEEPER between its request and the answer. The
 *   answer still makes KEEPER NORMAL, at once, and CALLER follows, in view 1.
 * - higher: NEXT dies. CALLER's timer runs out first, and its call for view 2
 *   ends KEEPER's catch-up before KEEPER's own timer does. View 2 starts.
 * - dead: NEXT dies, and KEEPER hears calls for view 1 alone. Its election timer
 *   moves it to view 2 exactly view_timeout_ns after its catch-up began, and
 *   the live members elect.
 *
 * Every case runs under both durability modes. */

enum { FIRST, NEXT, CALLER, KEEPER, OTHER, COUNT };
enum {
    HEARTBEAT = 10,    /* mem_options' heartbeat_ns. */
    VIEW_TIMEOUT = 50, /* Its view_timeout_ns. */
    RETRY = 5,         /* Its retry_ns. */
    FEW = 5            /* View timeouts that the live members settle in. */
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[COUNT];
    uint64_t now;
    uint64_t since; /* When KEEPER's catch-up began. */
    uint32_t held;  /* Members that miss START_VIEW, and that what else a
                     * primary sends waits for, until take(). */
    bool shut;      /* KEEPER hears nothing of a view past 1. */
    uint32_t calls; /* For view 1 that reached KEEPER from CALLER. */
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

static bool in(uint32_t i, uint32_t state, uint64_t view)
{
    return status(i).state == state && status(i).view == view;
}

static bool lost(const struct vsr_message *m, uint32_t to)
{
    return !mem_node_alive(g.nodes[to]) ||
           !mem_node_alive(g.nodes[m->from - 1]) ||
           (g.shut && to == KEEPER && m->view > 1) ||
           ((g.held & bit(to)) != 0 && m->type == VSR_MSG_START_VIEW);
}

static bool waits(const struct vsr_message *m, uint32_t to)
{
    return (g.held & bit(to)) != 0 &&
           (m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT ||
            m->type == VSR_MSG_NEW_STATE || m->type == VSR_MSG_LOG);
}

static bool deliver(size_t i)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
    const bool call = m->type == VSR_MSG_START_VIEW_CHANGE && m->view == 1 &&
                      m->from == CALLER + 1 && to == KEEPER + 1;
    if (!mem_cluster_deliver(g.cluster, i))
        return false;
    g.calls += call ? 1 : 0;
    return true;
}

/* Steps every member and the network until nothing but what waits is left.
 * Time stands still. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < COUNT; i++) {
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
            if (lost(m, (uint32_t)to - 1))
                mem_cluster_drop(g.cluster, i);
            else if (waits(m, (uint32_t)to - 1) || !deliver(i))
                continue;
            progress = true;
            break;
        }
        if (!progress) {
            mem_cluster_check(g.cluster);
            return;
        }
    }
    CHECK(false);
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < COUNT; i++) {
            if (!mem_node_alive(g.nodes[i]))
                continue;
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

/* Delivers the oldest message of a type that waits for KEEPER, if any. */
static bool take(uint32_t type)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
        if (to != KEEPER + 1 || m->type != type || m->view != 1)
            continue;
        CHECK(m->from == NEXT + 1 && deliver(i));
        pump();
        return true;
    }
    return false;
}

/* True once the client is told OK. */
static bool request(uint32_t at, uint64_t client, uint64_t number)
{
    const struct vsr_span span = {"write", 5};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    const uint64_t route = client * 1000 + number;
    const struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    (void)mem_node_event(g.nodes[at], &event);
    pump();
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

/* Runs until NEXT leads view 1 and KEEPER catches up in it: its request is out
 * and the answer waits. CALLER is in a view round of that view. */
static void catch_up(uint32_t durability)
{
    static const struct vsr_member members[COUNT] = {{1, VSR_MEMBER_FULL, 0},
                                                     {2, VSR_MEMBER_FULL, 0},
                                                     {3, VSR_MEMBER_FULL, 0},
                                                     {4, VSR_MEMBER_FULL, 0},
                                                     {5, VSR_MEMBER_FULL, 0}};
    static const struct vsr_membership membership = {0, members, COUNT, 2};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < COUNT; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    for (uint64_t k = 1; k <= 4; k++)
        CHECK(request(FIRST, 50, k));
    run(HEARTBEAT + 2);

    mem_node_crash(g.nodes[FIRST]);
    g.held = bit(CALLER) | bit(KEEPER);
    for (uint32_t k = 0; !in(NEXT, VSR_STATE_NORMAL, 1); k++) {
        CHECK(k < 2 * VIEW_TIMEOUT);
        run(1);
    }
    /* CALLER's timer started by now, so it runs out before KEEPER's. */
    run(1);
    for (uint32_t k = 0; !take(VSR_MSG_COMMIT); k++) {
        CHECK(k < 2 * HEARTBEAT);
        run(1);
    }
    g.since = g.now;
    g.calls = 0;
    CHECK(in(CALLER, VSR_STATE_VIEW_CHANGE, 1));
    CHECK(in(KEEPER, VSR_STATE_VIEW_CHANGE, 1));
    bool answered = false;
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
        answered |= to == KEEPER + 1 && m->type == VSR_MSG_NEW_STATE;
    }
    CHECK(answered);
}

/* Every live member is NORMAL in the view. */
static bool together(uint64_t view)
{
    for (uint32_t i = 0; i < COUNT; i++)
        if (mem_node_alive(g.nodes[i]) && !in(i, VSR_STATE_NORMAL, view))
            return false;
    return true;
}

/* Nothing waits any more. The live members settle in the view, stay in it and
 * serve. */
static void settle(uint64_t view, uint32_t primary)
{
    g.held = 0;
    g.shut = false;
    for (uint32_t k = 0; k < FEW * VIEW_TIMEOUT && !together(view); k++)
        run(1);
    CHECK(together(view));
    CHECK(request(primary, 70, 1));
    run(FEW * VIEW_TIMEOUT);
    CHECK(together(view) && status(primary).primary == (uint64_t)primary + 1);
    for (uint32_t i = 0; i < COUNT; i++)
        CHECK(!mem_node_alive(g.nodes[i]) ||
              status(i).committed == status(primary).committed);
    mem_cluster_destroy(g.cluster);
}

static void kept(uint32_t durability)
{
    catch_up(durability);
    for (uint32_t k = 0; g.calls == 0; k++) {
        CHECK(k <= RETRY);
        run(1);
    }
    CHECK(in(KEEPER, VSR_STATE_VIEW_CHANGE, 1));
    /* The answers to its requests, and the chunks it then fetches. A member that
     * gave the catch-up up would drop them. No time passes. */
    while (take(VSR_MSG_NEW_STATE) || take(VSR_MSG_LOG))
        ;
    CHECK(in(KEEPER, VSR_STATE_NORMAL, 1));
    settle(1, NEXT);
}

static void higher(uint32_t durability)
{
    catch_up(durability);
    mem_node_crash(g.nodes[NEXT]);
    while (status(KEEPER).view == 1) {
        CHECK(g.now + 1 < g.since + VIEW_TIMEOUT);
        run(1);
    }
    CHECK(in(KEEPER, VSR_STATE_VIEW_CHANGE, 2));
    settle(2, CALLER);
}

static void dead(uint32_t durability)
{
    catch_up(durability);
    mem_node_crash(g.nodes[NEXT]);
    g.shut = true;
    while (g.now + 1 < g.since + VIEW_TIMEOUT) {
        run(1);
        CHECK(in(KEEPER, VSR_STATE_VIEW_CHANGE, 1));
    }
    CHECK(g.calls > 0);
    run(1);
    CHECK(in(KEEPER, VSR_STATE_VIEW_CHANGE, 2));
    settle(2, CALLER);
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
        RUN("kept", kept(modes[m]));
        RUN("higher", higher(modes[m]));
        RUN("dead", dead(modes[m]));
    }
    return 0;
}
