#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A DO_VIEW_CHANGE sent before its sender lost its state must not elect a
 * primary whose log lacks an answered write.
 *
 * Found by reading the protocol: a member votes for a new view, crashes, loses
 * its state, recovers into an older view and there helps commit a write whose
 * client is told OK. Its earlier vote, only delayed until then, still counted
 * at the primary of the new view, which then started without the write and put
 * another in its place. No more than f members are ever down, recovering or
 * unreachable, and messages are only delayed or lost.
 *
 * - three_members is that schedule with f = 1.
 * - five_members_round is the same with f = 2. The last voter votes after the
 *   write is answered, so a vote must echo a nonce drawn once q members had
 *   called, not one drawn when the primary entered the view.
 * - five_members_run has two members vote in the current round although the
 *   calls the primary holds are of runs that ended before it. Only the
 *   comparison of the run drops their votes.
 * - restarted_members proves that votes still complete a view change after every
 *   member has lost its state once.
 * - restarted_voter proves that a voter that lost its state between its call and
 *   its vote joins the election with its next call.
 *
 * docs/protocol.md "Messages from before a crash" gives the argument that these
 * schedules attack. */

enum { MAX = 5, ANSWERS = 32 };
/* What a crash takes: the unflushed state, the disk, or nothing synced. */
enum mode { REPLICATED, DISK_LOST, DISK_KEPT };

/* The eleventh write follows ten others. */
enum { PRECIOUS_OP = 11 };
#define NONE UINT64_MAX

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[MAX];
    uint32_t count;
    enum mode mode;
    uint64_t now;
    uint64_t incarnation;
    /* Messages of this view wait in the network for take(), and those of the
     * views between zero and it are lost. NONE delivers everything. */
    uint64_t held;
    uint32_t deaf;   /* Members that nothing reaches. */
    uint32_t cut;    /* Members that nothing reaches or leaves. */
    uint32_t misses; /* Members that miss the eleventh write. */
    uint32_t silent; /* Members that hear of no commitment past the tenth. */
    struct vsr_request_id answered[ANSWERS]; /* Writes answered OK. */
    uint32_t answers;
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

static bool lost(const struct vsr_message *m, uint32_t to)
{
    if ((g.deaf & bit(to)) != 0 ||
        (g.cut & (bit(to) | bit((uint32_t)m->from - 1))) != 0 ||
        (g.held != NONE && m->view != 0 && m->view < g.held))
        return true;
    if (m->view != 0)
        return false;
    if (m->type == VSR_MSG_PREPARE) {
        const struct vsr_prepare *prepare = m->body;
        return ((g.misses & bit(to)) != 0 && m->number >= PRECIOUS_OP) ||
               (((g.misses | g.silent) & bit(to)) != 0 &&
                prepare->committed >= PRECIOUS_OP);
    }
    return m->type == VSR_MSG_COMMIT && m->number >= PRECIOUS_OP &&
           ((g.misses | g.silent) & bit(to)) != 0;
}

/* Steps every member and the network until nothing but held messages is left.
 * Time stands still. */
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
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            uint64_t to;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, i, &to);
            if (lost(m, (uint32_t)to - 1))
                mem_cluster_drop(g.cluster, i);
            else if (m->view == g.held || !mem_cluster_deliver(g.cluster, i))
                continue;
            progress = true;
            break;
        }
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Delivers the oldest held message of a type from one member to another. */
static void take(uint32_t from, uint32_t to, uint32_t type)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t target;
        const struct vsr_message *m =
            mem_cluster_message(g.cluster, i, &target);
        if (m->from != from + 1 || target != to + 1 || m->type != type ||
            m->view != g.held)
            continue;
        CHECK(mem_cluster_deliver(g.cluster, i));
        pump();
        return;
    }
    fprintf(stderr, "no held message of type %u from %u to %u\n", type, from,
            to);
    CHECK(false);
}

static void run(uint32_t ticks, uint32_t members)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < g.count; i++) {
            if ((members & bit(i)) == 0 || !mem_node_alive(g.nodes[i]))
                continue;
            uint32_t tries = 0;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

/* A member stops hearing from the others and times out until it is in a view,
 * whose messages are held from then on. */
static void time_out(uint32_t i, uint64_t view)
{
    g.held = view;
    g.deaf = bit(i);
    for (uint32_t k = 0; k < 600 && status(i).view < view; k++)
        run(1, UINT32_MAX);
    g.deaf = 0;
    CHECK(status(i).view == view && status(i).primary == (uint64_t)i + 1);
}

/* True once the client is told OK. */
static bool request(uint32_t at, uint64_t client, uint64_t number,
                    const char *text, uint32_t ticking)
{
    struct vsr_span span = {text, strlen(text)};
    struct vsr_blob body = {&span, span.size, 1, 0};
    uint64_t route = client * 1000 + number;
    struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    (void)mem_node_event(g.nodes[at], &event);
    pump();
    run(4, ticking);
    for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
        uint64_t answered;
        const struct vsr_reply *reply =
            mem_node_reply(g.nodes[at], i - 1, &answered);
        if (answered != route)
            continue;
        if (reply->status != VSR_REPLY_OK)
            return false;
        CHECK(g.answers < ANSWERS);
        g.answered[g.answers++] = rq.id;
        return true;
    }
    return false;
}

/* A member without a vote in doubt: it loses what the mode makes a crash lose,
 * and runs until it is NORMAL again. */
static void crash_and_recover(uint32_t i, uint32_t ticking)
{
    mem_node_crash(g.nodes[i]);
    if (g.mode == DISK_LOST)
        mem_node_lose_disk(g.nodes[i]);
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
    for (uint32_t k = 0; k < 400 && status(i).state != VSR_STATE_NORMAL; k++)
        run(1, ticking);
    CHECK(status(i).state == VSR_STATE_NORMAL);
}

/* The same, in a schedule whose new view has no primary yet. */
static void crash_below(uint32_t i, uint32_t ticking)
{
    crash_and_recover(i, ticking);
    CHECK(status(i).view == 0);
}

static void start(uint32_t count, enum mode mode)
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
    g.mode = mode;
    g.incarnation = 900;
    g.held = NONE;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = mode == REPLICATED ? VSR_REPLICATED : VSR_DURABLE;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1, UINT32_MAX);
    for (uint64_t k = 1; k < PRECIOUS_OP; k++)
        CHECK(request(0, 50, k, "first", UINT32_MAX));
    run(12, UINT32_MAX);
}

static uint32_t elected(void)
{
    for (uint32_t i = 0; i < g.count; i++) {
        if ((g.cut & bit(i)) != 0 || !mem_node_alive(g.nodes[i]))
            continue;
        const struct vsr_status s = status(i);
        if (s.state == VSR_STATE_NORMAL && s.primary == (uint64_t)i + 1)
            return i;
    }
    return MAX;
}

/* Runs the members left until every one of them is NORMAL in one view. */
static uint32_t elect(void)
{
    for (uint32_t k = 0; k < 1000; k++) {
        const uint32_t primary = elected();
        bool together = primary != MAX;
        for (uint32_t i = 0; together && i < g.count; i++)
            if ((g.cut & bit(i)) == 0 && mem_node_alive(g.nodes[i]))
                together = status(i).state == VSR_STATE_NORMAL &&
                           status(i).view == status(primary).view;
        if (together)
            return primary;
        run(1, UINT32_MAX);
    }
    CHECK(false);
}

static bool holds(const struct vsr_entry *entry, const char *text)
{
    const struct vsr_span span = {text, strlen(text)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    return entry->type == VSR_REQUEST_COMMAND &&
           mem_blob_equal(entry->body, &body);
}

/* The entry a member has stored, whatever its earlier runs executed. */
static const struct vsr_entry *stored(uint32_t i, uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_entry(store, mem_store_readable(store), op);
}

/* Another client's write commits, and the log it commits in has every write
 * answered before it. */
static void check_answers(uint32_t primary)
{
    CHECK(request(primary, 70, 1, "OTHER", UINT32_MAX));
    run(12, UINT32_MAX);
    const uint64_t end = status(primary).committed;
    for (uint32_t k = 0; k < g.answers; k++) {
        uint32_t found = 0;
        for (uint64_t op = 1; op <= end; op++) {
            const struct vsr_entry *entry = stored(primary, op);
            CHECK(entry != NULL);
            if (memcmp(&entry->request, &g.answered[k],
                       sizeof(g.answered[k])) == 0)
                found++;
        }
        CHECK(found == 1);
    }
}

/* The eleventh entry is the answered write on every member that has one. */
static void check_kept(uint32_t primary)
{
    uint32_t have = 0;
    check_answers(primary);
    for (uint32_t i = 0; i < g.count; i++) {
        const struct vsr_entry *entry =
            mem_node_history(g.nodes[i], PRECIOUS_OP);
        CHECK(entry == NULL || holds(entry, "PRECIOUS"));
        entry = stored(i, PRECIOUS_OP);
        CHECK(entry == NULL || holds(entry, "PRECIOUS"));
        have += entry != NULL;
    }
    CHECK(have > (g.count - 1) / 2);
}

/* OLD is the primary of view 0, NEW that of view 4. */
static void three_members(enum mode mode)
{
    enum { OLD, NEW, VOTER };
    start(3, mode);
    g.held = 4;
    time_out(NEW, 4);

    crash_below(NEW, UINT32_MAX);
    take(NEW, VOTER, VSR_MSG_START_VIEW_CHANGE);
    CHECK(status(VOTER).view == 4);
    crash_below(VOTER, UINT32_MAX);

    g.misses = bit(NEW);
    g.silent = bit(VOTER);
    CHECK(request(OLD, 60, 1, "PRECIOUS", UINT32_MAX));

    g.cut = bit(OLD);
    g.held = NONE;
    pump();
    for (uint32_t k = 0; k < 200 && status(NEW).state != VSR_STATE_NORMAL; k++)
        run(1, bit(NEW));
    CHECK(status(NEW).state == VSR_STATE_NORMAL && status(NEW).view >= 4);
    check_kept(elect());
    CHECK(status(NEW).state == VSR_STATE_NORMAL);
    mem_cluster_destroy(g.cluster);
}

/* The same crashes with every synced byte kept. A member that voted stays in
 * the view it voted in, so the group follows it instead of leaving the vote
 * behind, and the late messages find nobody below their view. */
static void three_members_kept(void)
{
    enum { OLD, NEW, VOTER };
    start(3, DISK_KEPT);
    g.held = 4;
    time_out(NEW, 4);
    mem_node_crash(g.nodes[NEW]);
    CHECK(mem_node_restart(g.nodes[NEW], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
    pump();
    CHECK(status(NEW).view == 4);
    take(NEW, VOTER, VSR_MSG_START_VIEW_CHANGE);
    CHECK(status(VOTER).view == 4);
    mem_node_crash(g.nodes[VOTER]);
    CHECK(mem_node_restart(g.nodes[VOTER],
                           (struct vsr_id){++g.incarnation, 1}) == VSR_OK);
    pump();
    CHECK(status(VOTER).view == 4);

    /* Two members are in view 4, so view 0 answers nothing more. The group
     * meets in a later view, while view 4 stays in the network. */
    uint32_t primary = elect();
    CHECK(status(primary).view > 4);
    CHECK(request(primary, 60, 1, "PRECIOUS", UINT32_MAX));
    g.held = NONE;
    g.cut = bit(primary);
    pump();
    check_kept(elect());
    mem_cluster_destroy(g.cluster);
}

static void five_members_round(enum mode mode)
{
    enum { OLD, NEW, VOTER, LAST, HELPER };
    start(5, mode);
    time_out(NEW, 1);
    /* NEW's clock stands still from here on. */
    const uint32_t others = ~bit(NEW);

    /* HELPER calls for view 1 and forgets it. */
    take(NEW, HELPER, VSR_MSG_START_VIEW_CHANGE);
    crash_below(HELPER, others);
    /* VOTER holds three calls, votes and forgets it. */
    take(NEW, VOTER, VSR_MSG_START_VIEW_CHANGE);
    take(HELPER, VOTER, VSR_MSG_START_VIEW_CHANGE);
    CHECK(status(VOTER).view == 1);
    crash_below(VOTER, others);

    /* OLD, VOTER and HELPER commit the write, LAST misses it. */
    g.misses = bit(LAST);
    g.silent = bit(VOTER) | bit(HELPER);
    CHECK(request(OLD, 60, 1, "PRECIOUS", others));
    g.cut = bit(OLD);

    /* LAST enters view 1 and votes only now, for the same call. */
    take(VOTER, LAST, VSR_MSG_START_VIEW_CHANGE);
    take(NEW, LAST, VSR_MSG_START_VIEW_CHANGE);
    CHECK(status(LAST).view == 1);

    /* NEW holds the call of the run that cast each vote before it gets the
     * vote. */
    take(VOTER, NEW, VSR_MSG_START_VIEW_CHANGE);
    take(LAST, NEW, VSR_MSG_START_VIEW_CHANGE);
    take(VOTER, NEW, VSR_MSG_DO_VIEW_CHANGE);
    take(LAST, NEW, VSR_MSG_DO_VIEW_CHANGE);

    g.held = NONE;
    pump();
    check_kept(elect());
    mem_cluster_destroy(g.cluster);
}

static void five_members_run(enum mode mode)
{
    enum { OLD, NEW, FIRST, SECOND, HELPER };
    start(5, mode);
    time_out(NEW, 1);
    /* NEW's clock stands still from here on. */
    const uint32_t others = ~bit(NEW);

    /* FIRST and SECOND call for view 1 and forget it. Their calls start a round
     * when nobody but NEW is in view 1 any more. */
    take(NEW, FIRST, VSR_MSG_START_VIEW_CHANGE);
    crash_below(FIRST, others);
    take(NEW, SECOND, VSR_MSG_START_VIEW_CHANGE);
    crash_below(SECOND, others);
    take(FIRST, NEW, VSR_MSG_START_VIEW_CHANGE);
    take(SECOND, NEW, VSR_MSG_START_VIEW_CHANGE);

    /* FIRST votes in that round and forgets it too. */
    take(NEW, FIRST, VSR_MSG_START_VIEW_CHANGE);
    take(SECOND, FIRST, VSR_MSG_START_VIEW_CHANGE);
    CHECK(status(FIRST).view == 1);
    crash_below(FIRST, others);

    /* OLD, FIRST and HELPER commit the write, SECOND misses it. */
    g.misses = bit(SECOND);
    g.silent = bit(FIRST) | bit(HELPER);
    CHECK(request(OLD, 60, 1, "PRECIOUS", others));
    g.cut = bit(OLD);

    /* SECOND votes in the round as well. Both votes overtake the calls of the
     * runs that cast them. */
    take(NEW, SECOND, VSR_MSG_START_VIEW_CHANGE);
    take(FIRST, SECOND, VSR_MSG_START_VIEW_CHANGE);
    CHECK(status(SECOND).view == 1);
    take(FIRST, NEW, VSR_MSG_DO_VIEW_CHANGE);
    take(SECOND, NEW, VSR_MSG_DO_VIEW_CHANGE);

    g.held = NONE;
    pump();
    check_kept(elect());
    mem_cluster_destroy(g.cluster);
}

static void restarted_members(uint32_t count, enum mode mode)
{
    start(count, mode);
    for (uint32_t i = 0; i < count; i++) {
        crash_and_recover(i, UINT32_MAX);
        CHECK(request(elect(), 60, (uint64_t)i + 1, "between", UINT32_MAX));
    }
    mem_node_crash(g.nodes[elect()]);
    check_answers(elect());
    mem_cluster_destroy(g.cluster);
}

/* OLD and SPARE can't be reached, so the election needs the vote of VOTER. */
static void restarted_voter(enum mode mode)
{
    enum { OLD, NEW, VOTER, HELPER, SPARE };
    start(5, mode);
    time_out(NEW, 1);
    /* NEW's clock stands still from here on. */
    const uint32_t others = ~bit(NEW);
    take(NEW, VOTER, VSR_MSG_START_VIEW_CHANGE);
    crash_below(VOTER, others);
    g.cut = bit(OLD) | bit(SPARE);

    /* NEW starts a round with the call of VOTER's earlier run. */
    take(VOTER, NEW, VSR_MSG_START_VIEW_CHANGE);
    take(NEW, HELPER, VSR_MSG_START_VIEW_CHANGE);
    take(HELPER, NEW, VSR_MSG_START_VIEW_CHANGE);
    /* VOTER comes back into the view, and its vote overtakes its call. */
    take(NEW, VOTER, VSR_MSG_START_VIEW_CHANGE);
    take(HELPER, VOTER, VSR_MSG_START_VIEW_CHANGE);
    take(NEW, HELPER, VSR_MSG_START_VIEW_CHANGE);
    take(VOTER, HELPER, VSR_MSG_START_VIEW_CHANGE);
    take(HELPER, NEW, VSR_MSG_DO_VIEW_CHANGE);
    take(VOTER, NEW, VSR_MSG_DO_VIEW_CHANGE);
    CHECK(status(NEW).state == VSR_STATE_VIEW_CHANGE);

    /* The call starts the round that elects NEW, without waiting for a timer. */
    take(VOTER, NEW, VSR_MSG_START_VIEW_CHANGE);
    take(NEW, VOTER, VSR_MSG_START_VIEW_CHANGE);
    take(NEW, HELPER, VSR_MSG_START_VIEW_CHANGE);
    take(HELPER, NEW, VSR_MSG_DO_VIEW_CHANGE);
    CHECK(status(NEW).state == VSR_STATE_VIEW_CHANGE);
    take(VOTER, NEW, VSR_MSG_DO_VIEW_CHANGE);
    CHECK(status(NEW).state == VSR_STATE_NORMAL && status(NEW).view == 1);

    g.held = NONE;
    pump();
    check_answers(elect());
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
    RUN("three replicated", three_members(REPLICATED));
    RUN("three lost", three_members(DISK_LOST));
    RUN("three kept", three_members_kept());
    RUN("round replicated", five_members_round(REPLICATED));
    RUN("round lost", five_members_round(DISK_LOST));
    RUN("run replicated", five_members_run(REPLICATED));
    RUN("run lost", five_members_run(DISK_LOST));
    RUN("members replicated", restarted_members(3, REPLICATED));
    RUN("members lost", restarted_members(3, DISK_LOST));
    RUN("members five replicated", restarted_members(5, REPLICATED));
    RUN("members five lost", restarted_members(5, DISK_LOST));
    RUN("voter replicated", restarted_voter(REPLICATED));
    RUN("voter lost", restarted_voter(DISK_LOST));
    return 0;
}
