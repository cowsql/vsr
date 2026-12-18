#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A START_VIEW that a COMMIT of its own view overtook is an older message of a
 * healthy primary, not a contradiction.
 *
 * docs/design/core/transition.md "The view-change round", START_VIEW.
 *
 * Origin: seeds 2751 and 2961 of tests/fuzzy/cluster, profile 221. The primary
 * of a new view sent START_VIEW, then committed more and sent COMMIT. A member
 * that got the COMMIT first knew more committed than the START_VIEW's log held,
 * took that for a broken invariant and failed. Nothing was lost and nobody had
 * crashed.
 *
 * OLD leads view 0 and NEW view 1, which the two start together. What view 1
 * sends to LATE waits in the network until the schedule delivers it.
 *
 * - catch_up: the COMMIT puts LATE, in view 0 or already called to view 1, in a
 *   catch-up. The START_VIEW changes nothing: the answer LATE had asked for then
 *   completes the catch-up, without a timer.
 * - normal: LATE is NORMAL in view 1, and the STORE of its commitment is held
 *   when the START_VIEW arrives. It stays NORMAL and acknowledges what it holds.
 * - holds_floor: the COMMIT names the last entry of the START_VIEW's log. LATE
 *   takes that log, though its catch-up is never answered.
 * - contradiction: a later view whose log lacks an entry known committed is
 *   no older message. It still fails the replica.
 *
 * Every case runs under both durability modes. */

enum { OLD, NEW, LATE, COUNT };

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[COUNT];
    uint64_t now;
    bool silent;   /* NEW hears nothing from OLD. */
    bool uncalled; /* No START_VIEW_CHANGE reaches LATE. */
    bool stuck;    /* LATE's STOREs don't complete. */
    uint32_t held; /* Types of view 1 to or from LATE that wait for take(). */
} g;

static uint32_t bit(uint32_t i)
{
    return UINT32_C(1) << i;
}

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    return s;
}

static void check_healthy(void)
{
    for (uint32_t i = 0; i < COUNT; i++)
        CHECK(status(i).failure.code == VSR_FAILURE_NONE);
    mem_cluster_check(g.cluster);
}

static bool lost(const struct vsr_message *m, uint64_t to)
{
    return (g.silent && m->from == OLD + 1 && to == NEW + 1) ||
           (g.uncalled && m->type == VSR_MSG_START_VIEW_CHANGE &&
            to == LATE + 1);
}

static bool waits(const struct vsr_message *m, uint64_t to)
{
    return m->view != 0 && (m->from == LATE + 1 || to == LATE + 1) &&
           (g.held & bit(m->type)) != 0;
}

static bool complete_one(uint32_t i)
{
    for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
        if (g.stuck && i == LATE &&
            mem_node_effect(g.nodes[i], j)->type == VSR_OP_STORE)
            continue;
        if (mem_node_complete(g.nodes[i], j, VSR_IO_OK))
            return true;
    }
    return false;
}

/* Steps every member and the network until nothing but what is held is left.
 * Time stands still. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < COUNT; i++) {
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
            else if (waits(m, to) || !mem_cluster_deliver(g.cluster, i))
                continue;
            progress = true;
            break;
        }
        check_healthy();
        if (!progress)
            return;
    }
    CHECK(false);
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < COUNT; i++) {
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

/* The last held message of a type to or from LATE, and how many there are. */
static const struct vsr_message *held(uint32_t type, size_t *index,
                                      size_t *count)
{
    const struct vsr_message *found = NULL;
    *count = 0;
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
        if (m->type != type || !waits(m, to))
            continue;
        found = m;
        *index = i;
        (*count)++;
    }
    return found;
}

static uint64_t held_number(uint32_t type)
{
    size_t index, count;
    const struct vsr_message *m = held(type, &index, &count);
    CHECK(m != NULL);
    return m->number;
}

/* Delivers the last held message of a type to LATE and loses the others. */
static void take(uint32_t type)
{
    size_t index, count;
    CHECK(held(type, &index, &count) != NULL);
    CHECK(mem_cluster_deliver(g.cluster, index));
    while (held(type, &index, &count) != NULL)
        mem_cluster_drop(g.cluster, index);
    pump();
}

/* A write that commits at once. */
static void commit(uint32_t at, uint64_t number)
{
    static const struct vsr_span span = {"write", 5};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    const struct vsr_request rq = {
        {{50, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, number, &rq, 1};
    const uint64_t before = status(at).committed;
    CHECK(mem_node_event(g.nodes[at], &event).consumed == 1);
    pump();
    CHECK(status(at).committed == before + 1);
}

/* NEW leads view 1 with OLD. LATE has heard nothing of it but, if called, the
 * calls for it. */
static void start(uint32_t durability, bool called)
{
    static const struct vsr_member members[COUNT] = {{1, VSR_MEMBER_FULL, 0},
                                                     {2, VSR_MEMBER_FULL, 0},
                                                     {3, VSR_MEMBER_FULL, 0}};
    static const struct vsr_membership membership = {0, members, COUNT, 1};
    memset(&g, 0, sizeof(g));
    g.held = bit(VSR_MSG_START_VIEW) | bit(VSR_MSG_PREPARE) |
             bit(VSR_MSG_COMMIT) | bit(VSR_MSG_NEW_STATE);
    g.uncalled = !called;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < COUNT; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1);
    for (uint64_t k = 1; k <= 4; k++)
        commit(OLD, k);
    run(12);
    g.silent = true;
    for (uint32_t k = 0; k < 100 && status(OLD).view == 0; k++)
        run(1);
    g.silent = false;
    /* OLD repeats the call that NEW didn't hear. */
    for (uint32_t k = 0; k < 10 && status(OLD).state != VSR_STATE_NORMAL; k++)
        run(1);
    for (uint32_t i = OLD; i <= NEW; i++)
        CHECK(status(i).view == 1 && status(i).state == VSR_STATE_NORMAL);
    CHECK(status(LATE).view == (called ? 1 : 0));
    CHECK(status(LATE).state ==
          (called ? VSR_STATE_VIEW_CHANGE : VSR_STATE_NORMAL));
}

static void check_state(uint32_t state)
{
    CHECK(status(LATE).view == 1 && status(LATE).state == state);
}

/* View 1 goes on with LATE, which has everything committed. */
static void finish(uint64_t number)
{
    check_state(VSR_STATE_NORMAL);
    g.held = 0;
    commit(NEW, number);
    run(12);
    for (uint32_t i = 0; i < COUNT; i++) {
        CHECK(status(i).view == 1 && status(i).state == VSR_STATE_NORMAL);
        CHECK(status(i).committed == status(NEW).committed);
        CHECK(mem_node_applied(g.nodes[i]) == status(NEW).committed);
    }
    mem_cluster_destroy(g.cluster);
}

/* LATE hears in a COMMIT that view 1 committed the entry right after the last
 * one of its START_VIEW. */
static void overtake(void)
{
    commit(NEW, 5);
    CHECK(held_number(VSR_MSG_COMMIT) == held_number(VSR_MSG_START_VIEW) + 1);
    take(VSR_MSG_COMMIT);
    check_state(VSR_STATE_VIEW_CHANGE);
}

static void catch_up(uint32_t durability, bool called)
{
    start(durability, called);
    overtake();
    take(VSR_MSG_START_VIEW);
    check_state(VSR_STATE_VIEW_CHANGE);
    g.held &= ~bit(VSR_MSG_NEW_STATE);
    pump();
    finish(6);
}

static void normal(uint32_t durability)
{
    size_t index, count;
    start(durability, false);
    run(12);
    take(VSR_MSG_COMMIT);
    g.held &= ~bit(VSR_MSG_NEW_STATE);
    pump();
    check_state(VSR_STATE_NORMAL);

    /* Only now does view 1 commit more than its START_VIEW holds. */
    g.held &= ~bit(VSR_MSG_PREPARE);
    commit(NEW, 5);
    g.held |= bit(VSR_MSG_PREPARE_OK);
    g.stuck = true;
    const uint64_t committed = held_number(VSR_MSG_COMMIT);
    take(VSR_MSG_COMMIT);
    CHECK(status(LATE).committed < committed);
    CHECK(held_number(VSR_MSG_START_VIEW) + 1 == committed);
    take(VSR_MSG_START_VIEW);
    check_state(VSR_STATE_NORMAL);
    CHECK(held(VSR_MSG_PREPARE_OK, &index, &count) == NULL);
    g.stuck = false;
    pump();
    check_state(VSR_STATE_NORMAL);
    CHECK(held(VSR_MSG_PREPARE_OK, &index, &count) != NULL && count == 1);
    CHECK(held_number(VSR_MSG_PREPARE_OK) == committed);
    finish(6);
}

static void holds_floor(uint32_t durability)
{
    start(durability, false);
    run(12);
    CHECK(held_number(VSR_MSG_COMMIT) == held_number(VSR_MSG_START_VIEW));
    take(VSR_MSG_COMMIT);
    check_state(VSR_STATE_VIEW_CHANGE);
    take(VSR_MSG_START_VIEW);
    finish(5);
}

static void contradiction(uint32_t durability)
{
    size_t index, count;
    start(durability, false);
    overtake();
    /* NEW leads view 4 too. */
    struct vsr_message message = *held(VSR_MSG_START_VIEW, &index, &count);
    struct vsr_log_state state = *(const struct vsr_log_state *)message.body;
    message.view = state.view = state.last_normal_view = 4;
    message.body = &state;
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &message, 0};
    (void)mem_node_event(g.nodes[LATE], &event);
    CHECK(status(LATE).failure.code == VSR_FAILURE_INVARIANT);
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
        RUN("behind", catch_up(modes[m], false));
        RUN("called", catch_up(modes[m], true));
        RUN("normal", normal(modes[m]));
        RUN("holds", holds_floor(modes[m]));
        RUN("contradiction", contradiction(modes[m]));
    }
    return 0;
}
