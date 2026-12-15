# The lost committed write

The test for the goal `late-votes`. It runs on `tests/lib/memory_cluster`: the core
alone, with the test choosing which message arrives when. Three members, `f = 1`, and
never more than one of them down, recovering or cut off at a time. Messages are only
delayed or lost, as `docs/design/model.md` allows.

## Results

On the core of 3085ea5, which is also that of main at 96b85d2:

| Mode | What the crash loses | Result |
| --- | --- | --- |
| `VSR_REPLICATED` | unflushed state | the answered write is lost |
| `VSR_DURABLE` | the disk | the answered write is lost |
| `VSR_DURABLE` | nothing | safe: the group moves to view 5, and the test stops at its own check that a recovered member is in view 0 |

The harness has no way to lose a synced store. For the second row
`mem_store_crash` (`tests/lib/memory.c`) was changed to set `store->durable = 0`.

Output of the first row, shortened (state 3 is NORMAL, 4 is VIEW_CHANGE):

```text
ten writes answered           | OLD view 0 committed 10 | NEW view 0 committed 10 | VOTER view 0 committed 10
NEW timed out into view 4     | OLD view 0 committed 10 | NEW view 4 committed 10 | VOTER view 0 committed 10
  after NEW's crash           | OLD view 0 committed 10 | NEW view 0 committed 10 | VOTER view 0 committed 10
VOTER voted, vote delayed     | OLD view 0 committed 10 | NEW view 0 committed 10 | VOTER view 4 committed 10
  after VOTER's crash         | OLD view 0 committed 10 | NEW view 0 committed 10 | VOTER view 0 committed 10
eleventh write answered OK    | OLD view 0 committed 11 | NEW view 0 committed 10 | VOTER view 0 committed 10
OLD cut off, old vote arrives | OLD view 0 committed 11 | NEW view 4 committed 10 | VOTER view 4 committed 10
memory_cluster.c:1746: check failed: mem_entry_equal(node->committed_history[k], other->committed_history[k])
```

The review of the plan called treating a damaged `VSR_DURABLE` store as lost safe,
because the recovering member votes for nothing until `q` others answer. The second
row shows what that misses: the vote it sent before the crash.

The flaw is known for this family of protocols: Michael et al., "Recovering Shared
Objects Without Stable Storage", which also describes the crash vector. That is from
memory and was not looked up.

## The test

As a fix goes in, the last lines should check that the eleventh write survives.

```c
/* A DO_VIEW_CHANGE sent before a crash must not count after its sender has
 * recovered into an older view. Three members, f = 1, never more than one of
 * them down, recovering or unreachable at a time. Messages are only delayed
 * or lost. */
#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* OLD is the primary of view 0, NEW the primary of view 4. */
enum { OLD, NEW, VOTER, N };

static struct mem_cluster *cluster;
static struct mem_node *nodes[N];
static uint64_t now;
static bool release_call;  /* NEW's view-4 call reaches VOTER. */
static bool release_votes; /* Every delayed view-4 message arrives. */
static bool hide_commit;   /* NEW and VOTER miss OLD's newest commitment. */
static bool cut_old;

static struct vsr_status status(int i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(nodes[i]), &s);
    return s;
}

static void show(const char *what)
{
    static const char *const names[N] = {"OLD", "NEW", "VOTER"};
    printf("%-50s", what);
    for (int i = 0; i < N; i++) {
        struct vsr_status s = status(i);
        printf(" | %s state %u view %" PRIu64 " committed %" PRIu64, names[i],
               (unsigned)s.state, s.view, s.committed);
    }
    printf("\n");
    fflush(stdout);
}

/* 1 deliver, 0 keep in the network, -1 lose. */
static int rule(const struct vsr_message *m, uint64_t to)
{
    if (cut_old && (m->from == 1 || to == 1))
        return -1;
    if (m->view >= 1 && m->view <= 3)
        return -1;
    if (m->view == 4 && !release_votes)
        return release_call && to == 3 && m->from == 2 &&
               m->type == VSR_MSG_START_VIEW_CHANGE;
    if (hide_commit && m->from == 1 &&
        (m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT)) {
        if (to == 2)
            return -1;
        if (m->type == VSR_MSG_COMMIT && m->number >= 11)
            return -1;
        if (m->type == VSR_MSG_PREPARE &&
            ((const struct vsr_prepare *)m->body)->committed >= 11)
            return -1;
    }
    return 1;
}

static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (int i = 0; i < N; i++) {
            const struct mem_step s = mem_node_event(nodes[i], NULL);
            if (s.emitted || (s.flags & VSR_UPDATE_MORE))
                progress = true;
            for (size_t j = 0; j < mem_node_effects(nodes[i]); j++) {
                if (mem_node_complete(nodes[i], j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
            uint64_t to;
            const struct vsr_message *m = mem_cluster_message(cluster, i, &to);
            int r = rule(m, to);
            if (r == 0)
                continue;
            if (r < 0) {
                mem_cluster_drop(cluster, i);
                progress = true;
                break;
            }
            if (mem_cluster_deliver(cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(int i)
{
    for (int k = 0; k < 1000; k++)
        if (mem_node_time(nodes[i], now).consumed == 1)
            return;
    CHECK(false);
}

static void run(int count, int only)
{
    for (int k = 0; k < count; k++) {
        now++;
        for (int i = 0; i < N; i++)
            if (only < 0 || only == i)
                tick(i);
        pump();
    }
}

static bool request(int at, uint64_t client, uint64_t number, const char *text)
{
    struct vsr_span span = {text, strlen(text)};
    struct vsr_blob body = {&span, span.size, 1, 0};
    uint64_t route = client * 1000 + number;
    struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    (void)mem_node_event(nodes[at], &event);
    pump();
    run(4, -1);
    for (size_t i = mem_node_replies(nodes[at]); i > 0; i--) {
        uint64_t answered;
        const struct vsr_reply *reply =
            mem_node_reply(nodes[at], i - 1, &answered);
        if (answered == route)
            return reply->status == VSR_REPLY_OK;
    }
    return false;
}

static void crash_and_recover(int i, uint64_t incarnation)
{
    mem_node_crash(nodes[i]);
    CHECK(mem_node_restart(nodes[i], (struct vsr_id){incarnation, 1}) ==
          VSR_OK);
    tick(i);
    pump();
    for (int k = 0; k < 60 && status(i).state != VSR_STATE_NORMAL; k++)
        run(1, -1);
    show("  after the crash");
    CHECK(status(i).state == VSR_STATE_NORMAL);
    CHECK(status(i).view == 0);
}

int main(void)
{
    const struct vsr_member members[N] = {{1, VSR_MEMBER_FULL, 0},
                                          {2, VSR_MEMBER_FULL, 0},
                                          {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership membership = {0, members, N, 1};
    cluster = mem_cluster_create();
    for (int i = 0; i < N; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &membership);
        o.durability = getenv("DURABLE") ? VSR_DURABLE : VSR_REPLICATED;
        nodes[i] = mem_cluster_add(cluster, &o);
    }
    for (int i = 0; i < N; i++)
        tick(i);
    pump();
    for (uint64_t k = 1; k <= 10; k++)
        CHECK(request(OLD, 50, k, "first"));
    run(12, -1);
    show("ten writes answered");

    for (int k = 0; k < 600 && status(NEW).view < 4; k++)
        run(1, NEW);
    show("NEW timed out into view 4, its call is delayed");
    crash_and_recover(NEW, 900);

    release_call = true;
    pump();
    release_call = false;
    CHECK(status(VOTER).view == 4);
    show("VOTER got the call and voted, the vote is delayed");
    crash_and_recover(VOTER, 901);

    hide_commit = true;
    CHECK(request(OLD, 60, 1, "PRECIOUS"));
    show("the eleventh write is answered OK");

    cut_old = true;
    release_votes = true;
    pump();
    for (int k = 0; k < 200 && !(status(NEW).state == VSR_STATE_NORMAL &&
                                 status(NEW).view >= 4);
         k++)
        run(1, NEW);
    show("OLD is cut off, the delayed vote arrives");
    (void)request(NEW, 70, 1, "OTHER"); /* Aborts in the history check. */
    show("another client writes");
    mem_cluster_destroy(cluster);
    return 0;
}
```
