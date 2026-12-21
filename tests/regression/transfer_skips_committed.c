#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* A long committed log with no checkpoint could consume the whole election
 * timeout on every view change. Reproduce the stall over memory_cluster,
 * from the measurements for decisions/transfer-skips-committed. Count load
 * completions and fetches through the first election, and separately check
 * that a behind candidate fetches exactly its missing committed suffix. */

enum {
    OLD = 0,
    CANDIDATE = 1,
    DONOR = 2,
    NODES = 3,
    VIEW_TIMEOUT = 100,
    BATCH = 2,
    SHORT_PREFIX = 16,
    LONG_PREFIX = 240,
    SUFFIX = 3,
};

struct traffic {
    size_t loads;
    size_t gets;
};

struct run {
    struct mem_cluster *cluster;
    struct mem_node *node[NODES];
    struct traffic election;
    uint64_t now;
    uint64_t gap_next;
    uint64_t gap_end;
    bool hide_suffix;
    bool cut;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(node), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static void time_node(struct mem_node *node, uint64_t now)
{
    for (unsigned attempt = 0; attempt < 1000; attempt++) {
        const struct mem_step step = mem_node_time(node, now);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        if (step.consumed == 1)
            return;
    }
    CHECK(false);
}

static void observe(struct run *r, uint32_t type, uint64_t from, uint64_t to,
                    uint64_t first, uint64_t end)
{
    if (type == VSR_MSG_GET_LOG)
        r->election.gets++;
    if (r->gap_end == 0)
        return;
    if (type == VSR_MSG_GET_LOG) {
        CHECK(from == CANDIDATE + 1 && to == DONOR + 1);
        CHECK(first == r->gap_next && end == r->gap_end);
    } else if (type == VSR_MSG_LOG) {
        CHECK(from == DONOR + 1 && to == CANDIDATE + 1);
        CHECK(first == r->gap_next && end > first && end <= r->gap_end);
        r->gap_next = end;
    }
}

/* A tick completes the effects and hops pending at its start, but not any
 * they emit. Advancing time between chunks is essential to reproduce the
 * stall: the transfer cannot make several round trips in one tick. */
static void tick(struct run *r)
{
    size_t pending[NODES];
    for (size_t i = 0; i < NODES; i++)
        pending[i] = mem_node_effects(r->node[i]);
    const size_t messages = mem_cluster_messages(r->cluster);
    for (size_t i = 0, index = 0; i < messages; i++) {
        uint64_t to;
        const struct vsr_message *m =
            mem_cluster_message(r->cluster, index, &to);
        const uint64_t from = m->from;
        if ((r->cut && (from == OLD + 1 || to == OLD + 1)) ||
            (r->hide_suffix && from == OLD + 1 && to == CANDIDATE + 1)) {
            mem_cluster_drop(r->cluster, index);
            continue;
        }
        const uint32_t type = m->type;
        uint64_t first = 0, end = 0;
        if (type == VSR_MSG_GET_LOG) {
            const struct vsr_fetch *fetch = m->body;
            first = fetch->first;
            end = fetch->end;
        } else if (type == VSR_MSG_LOG) {
            const struct vsr_state_chunk *chunk = m->body;
            first = chunk->first;
            end = chunk->next;
        }
        if (mem_cluster_deliver(r->cluster, index)) {
            if (r->cut)
                observe(r, type, from, to, first, end);
        } else {
            index++;
        }
    }
    r->now++;
    for (size_t i = 0; i < NODES; i++) {
        struct mem_node *node = r->node[i];
        for (size_t j = 0, index = 0; j < pending[i]; j++) {
            const uint32_t type = mem_node_effect(node, index)->type;
            if (mem_node_complete(node, index, VSR_IO_OK)) {
                if (r->cut && i != OLD && type == VSR_OP_LOAD)
                    r->election.loads++;
            } else {
                index++;
            }
        }
        time_node(node, r->now);
    }
}

static void wait_applied(struct run *r, struct mem_node *node, uint64_t op)
{
    for (unsigned attempt = 0; attempt < VIEW_TIMEOUT; attempt++) {
        const struct vsr_status s = status(node);
        CHECK(s.state == VSR_STATE_NORMAL && s.view == 0);
        if (s.applied == op)
            return;
        tick(r);
    }
    CHECK(false);
}

static void submit(struct run *r, uint64_t op)
{
    const struct vsr_span span = {"entry", 5};
    const struct vsr_blob body = {&span, 5, 1, 0};
    const struct vsr_request request = {
        {{100, 1}, op}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, op, &request, 1};
    const struct mem_step step = mem_node_event(r->node[OLD], &event);
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    CHECK(step.consumed == 1);
    for (unsigned attempt = 0; attempt < VIEW_TIMEOUT; attempt++) {
        if (mem_node_replies(r->node[OLD]) == op) {
            uint64_t route;
            const struct vsr_reply *reply =
                mem_node_reply(r->node[OLD], (size_t)op - 1, &route);
            CHECK(route == op && reply->status == VSR_REPLY_OK &&
                  reply->op == op);
            return;
        }
        tick(r);
    }
    CHECK(false);
}

static void check_history(struct mem_node *node, uint64_t last)
{
    const struct vsr_status s = status(node);
    CHECK(s.committed == last && s.applied == last && s.checkpoint_op == 0);
    for (uint64_t op = 1; op <= last; op++) {
        const struct vsr_entry *entry = mem_node_history(node, op);
        CHECK(entry != NULL && entry->op == op && entry->view == 0);
        CHECK(entry->request.client.hi == 100 && entry->request.number == op);
    }
}

static void elect(struct run *r)
{
    r->cut = true;
    for (unsigned elapsed = 0; elapsed < 2 * VIEW_TIMEOUT; elapsed++) {
        tick(r);
        const struct vsr_status candidate = status(r->node[CANDIDATE]);
        const struct vsr_status donor = status(r->node[DONOR]);
        CHECK(candidate.view <= 1 && donor.view <= 1);
        if (candidate.view == 1 && candidate.state == VSR_STATE_NORMAL) {
            CHECK(candidate.primary == CANDIDATE + 1);
            return;
        }
    }
    CHECK(false && "no primary reached NORMAL in the first new view");
}

static struct traffic failover(uint64_t prefix, bool missing)
{
    const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                              {2, VSR_MEMBER_FULL, 0},
                                              {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership group = {0, members, NODES, 1};
    struct run r = {.cluster = mem_cluster_create()};
    for (size_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options(i + 1, &group);
        options.durability = VSR_REPLICATED;
        options.checkpoint_interval = 0;
        options.view_timeout_ns = VIEW_TIMEOUT;
        options.retry_ns = 20;
        options.transfer_timeout_ns = 200;
        options.limits.log_cache_entries = 4;
        options.limits.batch_entries = BATCH;
        r.node[i] = mem_cluster_add(r.cluster, &options);
    }
    for (unsigned i = 0; i < 10; i++)
        tick(&r);
    for (uint64_t op = 1; op <= prefix; op++)
        submit(&r, op);
    for (size_t i = 0; i < NODES; i++) {
        wait_applied(&r, r.node[i], prefix);
        check_history(r.node[i], prefix);
    }

    uint64_t last = prefix;
    if (missing) {
        r.hide_suffix = true;
        last = prefix + SUFFIX;
        for (uint64_t op = prefix + 1; op <= last; op++)
            submit(&r, op);
        wait_applied(&r, r.node[DONOR], last);
        check_history(r.node[DONOR], last);
        check_history(r.node[CANDIDATE], prefix);
        CHECK(status(r.node[CANDIDATE]).view == 0);
        r.gap_next = prefix + 1;
        r.gap_end = last + 1;
    }
    mem_cluster_check(r.cluster);

    elect(&r);
    check_history(r.node[CANDIDATE], last);
    if (missing) {
        CHECK(r.election.gets > 0);
        CHECK(r.gap_next == r.gap_end);
    }
    mem_cluster_check(r.cluster);
    mem_cluster_destroy(r.cluster);
    return r.election;
}

int main(void)
{
    /* Even just loading each batch of the long log takes more than a view. */
    const struct traffic long_log = failover(LONG_PREFIX, false);
    const struct traffic short_log = failover(SHORT_PREFIX, false);
    CHECK(long_log.loads == short_log.loads && long_log.gets == short_log.gets);
    CHECK(long_log.loads == 0 && long_log.gets == 0);
    failover(SHORT_PREFIX, true);
    return 0;
}
