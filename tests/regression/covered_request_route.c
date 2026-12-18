#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"
#include "protocol.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

/* A route that gave up its request is decided without it
 * (docs/design/core/requests.md "Client routes", reply rules 1, 3 and 5).
 *
 * Origin: `tests/fuzzy/cluster 9571 1 600 quiet 132`, whose schedule no longer
 * reaches it. A waiting route gives up its request's body once the entry is
 * stored. A restored checkpoint that covers the entry's op with another entry
 * sent the route back to be decided as a new request. The member, primary
 * again, proposed it without a body and latched VSR_FAILURE_INVARIANT; with an
 * entry of the request's number in the log cache, the comparison read the
 * missing body and crashed.
 *
 * In the COVERED scenarios, over three full members:
 *
 * 1. Replica OLD, the primary of view 0, commits request 1 of CLIENT at op 1.
 *    It stores request 2 at op 2, but no PREPARE of it reaches another
 *    member. The route waits for op 2 and has given up its request.
 * 2. Without OLD the others enter view 1, execute requests of OTHER at ops 2
 *    and 3, and checkpoint at op 3. In COVERED_EXECUTED op 3 is instead
 *    CLIENT's request 2, sent to the new primary as a retry.
 * 3. OLD rejoins and restores that checkpoint. The route reads its client's
 *    record again, and that load only ends with VSR_IO_RETRY.
 *
 * Then, by scenario:
 *
 * - COVERED_PRIMARY: OLD becomes the primary again and the load returns. The
 *   route is answered NOT_PRIMARY, and nothing is proposed for it. A new
 *   attempt is executed, once.
 * - COVERED_PENDING: the new primary proposes a retry of request 2, which OLD
 *   stores and caches, uncommitted. The load returns. The route waits for
 *   that entry and is answered by its execution.
 * - COVERED_EXECUTED: the load returns the record of request 2, which answers
 *   the route.
 *
 * In the HOLDING scenarios the route keeps its request: its REQUEST load is
 * held across a view change while the new primary proposes the same number,
 * which OLD caches, uncommitted. With the same contents (HOLDING_MATCH) the
 * route waits for that entry; with others (HOLDING_CONFLICT) it is answered
 * INVALID. */

enum scenario {
    COVERED_PRIMARY,
    COVERED_PENDING,
    COVERED_EXECUTED,
    HOLDING_MATCH,
    HOLDING_CONFLICT
};

enum {
    NODES = 3,
    OLD = 1, /* The primary of view 0. */
    NEW = 2, /* The primary of view 1. */
    THIRD = 3,
    CLIENT = 7, /* The route's client. */
    OTHER = 8,
    NUMBER = 2, /* The route's request. */
    BODY = 8,
    ROUTE = 100, /* OLD's route for it. */
    RETRY = 200, /* The route of a later attempt, at any member. */
    OTHER_ROUTE = 300
};

struct policy {
    uint64_t isolated;  /* Their messages are lost and their clocks stop. */
    uint64_t stopped;   /* The clocks of these stop. */
    uint64_t muted;     /* Heartbeats (PREPARE, COMMIT) of these are lost. */
    uint64_t held_to;   /* Messages to these replicas wait in the queue. */
    uint64_t held_from; /* Messages from these replicas wait in the queue. */
    bool loads;         /* OLD's CLIENT and REQUEST loads wait. */
    bool requests;      /* OLD's REQUEST loads wait. */
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
} g;

static uint64_t bit(uint64_t replica)
{
    return UINT64_C(1) << replica;
}

static struct mem_node *node(uint64_t replica)
{
    return g.nodes[replica - 1];
}

static struct vsr_status status(uint64_t replica)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(node(replica)), &s);
    if (s.failure.code != VSR_FAILURE_NONE)
        fprintf(stderr, "replica %" PRIu64 " failed with code %" PRIu32 "\n",
                replica, (uint32_t)s.failure.code);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static const struct vsr_protocol *protocol(uint64_t replica)
{
    return vsr_protocol_const(mem_node_core(node(replica)));
}

static bool held(const struct policy *policy, const struct vsr_op *op)
{
    if (op->type != VSR_OP_LOAD)
        return false;
    const uint32_t type = ((const struct vsr_store_read *)op->data)->type;
    return (type == VSR_LOAD_CLIENT && policy->loads) ||
           (type == VSR_LOAD_REQUEST && (policy->loads || policy->requests));
}

static size_t held_loads(const struct policy *policy)
{
    size_t count = 0;
    for (size_t j = 0; j < mem_node_effects(node(OLD)); j++)
        count += held(policy, mem_node_effect(node(OLD), j));
    return count;
}

/* One scheduler turn: every replica polls once and completes one effect, then
 * the first message that isn't held is delivered or lost. */
static bool turn(const struct policy *policy)
{
    bool progress = false;
    for (uint64_t r = 1; r <= NODES; r++) {
        struct mem_node *n = node(r);
        const struct mem_step step = mem_node_event(n, NULL);
        (void)status(r);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        progress |= step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
        for (size_t j = 0; j < mem_node_effects(n); j++) {
            if (r == OLD && held(policy, mem_node_effect(n, j)))
                continue;
            if (mem_node_complete(n, j, VSR_IO_OK)) {
                progress = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
        const bool heartbeat =
            m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT;
        if ((policy->isolated & (bit(to) | bit(m->from))) != 0 ||
            (heartbeat && (policy->muted & bit(m->from)) != 0)) {
            mem_cluster_drop(g.cluster, i);
            progress = true;
            break;
        }
        if ((policy->held_to & bit(to)) != 0 ||
            (policy->held_from & bit(m->from)) != 0)
            continue;
        if (mem_cluster_deliver(g.cluster, i))
            progress = true;
        break;
    }
    mem_cluster_check(g.cluster);
    return progress;
}

/* Runs until nothing is left but what the policy holds. */
static void settle(const struct policy *policy)
{
    for (unsigned t = 0; t < 100000; t++)
        if (!turn(policy))
            return;
    CHECK(false);
}

/* Asks for a held load to be issued again. One that stays outstanding for
 * view_timeout_ns is a stuck disk, and keeps its member out of view changes. */
static void retry_held(const struct policy *policy)
{
    struct mem_node *n = node(OLD);
    for (size_t j = 0; j < mem_node_effects(n); j++)
        if (held(policy, mem_node_effect(n, j))) {
            CHECK(mem_node_complete(n, j, VSR_IO_RETRY));
            settle(policy);
            return;
        }
}

static void tick(const struct policy *policy)
{
    settle(policy);
    retry_held(policy);
    g.now += 5;
    for (uint64_t r = 1; r <= NODES; r++) {
        if (((policy->isolated | policy->stopped) & bit(r)) != 0)
            continue;
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(node(r), g.now).consumed == 1)
                break;
        }
    }
    settle(policy);
}

/* Offers a request until it is taken. Its contents follow from the client, the
 * number and the variant. */
static void submit(uint64_t at, uint64_t client, uint64_t number,
                   uint64_t route, unsigned variant,
                   const struct policy *policy)
{
    unsigned char bytes[BODY];
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (unsigned char)(16 * client + number + i + 128 * variant);
    const struct vsr_span span = {bytes, sizeof(bytes)};
    const struct vsr_blob body = {&span, sizeof(bytes), 1, 0};
    const struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    for (unsigned attempt = 0;; attempt++) {
        CHECK(attempt < 1000);
        if (mem_node_event(node(at), &event).consumed == 1)
            return;
        (void)turn(policy);
    }
}

/* The last reply to a route, or NULL. */
static const struct vsr_reply *reply_to(uint64_t at, uint64_t route)
{
    for (size_t i = mem_node_replies(node(at)); i > 0; i--) {
        uint64_t answered;
        const struct vsr_reply *reply =
            mem_node_reply(node(at), i - 1, &answered);
        if (answered == route)
            return reply;
    }
    return NULL;
}

/* Runs until the route is answered, with this status. */
static const struct vsr_reply *check_reply(uint64_t at, uint64_t route,
                                           uint32_t expected,
                                           const struct policy *policy)
{
    const struct vsr_reply *reply;
    for (unsigned k = 0; (reply = reply_to(at, route)) == NULL; k++) {
        CHECK(k < 100);
        tick(policy);
    }
    if (reply->status != expected)
        fprintf(stderr,
                "replica %" PRIu64 " answered route %" PRIu64
                " with status %" PRIu32 ", not %" PRIu32 "\n",
                at, route, reply->status, expected);
    CHECK(reply->status == expected);
    CHECK(((reply->flags & VSR_REPLY_EXECUTED) != 0) ==
          (expected == VSR_REPLY_OK));
    return reply;
}

static void check_executed(uint64_t at, uint64_t route, uint64_t op,
                           const struct policy *policy)
{
    CHECK(check_reply(at, route, VSR_REPLY_OK, policy)->op == op);
}

/* Runs until every member that isn't isolated is NORMAL and applied op. */
static void converge(uint64_t op, const struct policy *policy)
{
    for (unsigned k = 0;; k++) {
        bool done = true;
        for (uint64_t r = 1; r <= NODES; r++) {
            const struct vsr_status s = status(r);
            if ((policy->isolated & bit(r)) == 0 &&
                (s.state != VSR_STATE_NORMAL || s.committed < op ||
                 s.applied < op))
                done = false;
        }
        if (done)
            return;
        CHECK(k < 400);
        tick(policy);
    }
}

static void checkpoint_at(uint64_t replica, uint64_t op,
                          const struct policy *policy)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(node(replica), &event).consumed == 1);
    for (unsigned k = 0; status(replica).checkpoint_op != op; k++) {
        CHECK(k < 200);
        tick(policy);
    }
}

/* Mutes each other primary in turn until this replica leads, then lets the
 * group settle. */
static void lead(uint64_t replica, struct policy policy)
{
    const uint64_t muted = policy.muted;
    for (unsigned k = 0;; k++) {
        CHECK(k < 400);
        const struct vsr_status s = status(replica);
        if (s.state == VSR_STATE_NORMAL && s.primary == replica)
            break;
        policy.muted = muted;
        for (uint64_t r = 1; r <= NODES; r++)
            if (r != replica && status(r).primary == r)
                policy.muted |= bit(r);
        tick(&policy);
    }
    policy.muted = muted;
    converge(status(replica).committed, &policy);
}

/* OLD's route for CLIENT's request. */
static const struct vsr_route *the_route(void)
{
    const struct vsr_protocol *p = protocol(OLD);
    const struct vsr_options o = mem_options(OLD, &p->current);
    for (uint32_t i = 0; i < o.limits.pending_requests; i++)
        if (p->routes[i].state != VSR_ROUTE_FREE && p->routes[i].route == ROUTE)
            return &p->routes[i];
    CHECK(false);
    return NULL;
}

/* How often CLIENT's request was executed, by the history of a member that
 * applied every op itself. */
static unsigned executions(void)
{
    unsigned count = 0;
    for (uint64_t op = 1; op <= status(NEW).applied; op++) {
        const struct vsr_entry *entry = mem_node_history(node(NEW), op);
        CHECK(entry != NULL);
        count += entry->request.client.hi == CLIENT &&
                 entry->request.number == NUMBER;
    }
    return count;
}

static void start(void)
{
    static const struct vsr_member members[NODES] = {
        {OLD, VSR_MEMBER_FULL, 0},
        {NEW, VSR_MEMBER_FULL, 0},
        {THIRD, VSR_MEMBER_FULL, 0}};
    static const struct vsr_membership group = {0, members, NODES, 1};
    const struct policy open = {0};
    g.cluster = mem_cluster_create();
    g.now = 0;
    for (uint64_t r = 1; r <= NODES; r++) {
        const struct vsr_options o = mem_options(r, &group);
        g.nodes[r - 1] = mem_cluster_add(g.cluster, &o);
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(node(r), 0).consumed == 1)
                break;
        }
    }
    settle(&open);
    CHECK(status(OLD).primary == OLD);
    submit(OLD, CLIENT, 1, 1, 0, &open);
    check_executed(OLD, 1, 1, &open);
    converge(1, &open);
}

/* Steps 1 to 3: the route is decided again once its load is released. */
static void cover(bool executed)
{
    const struct policy cut = {.isolated = bit(OLD)};
    const struct policy alone = {.isolated = bit(OLD), .loads = true};
    const struct policy waking = {.stopped = bit(OLD), .loads = true};
    const struct policy loading = {.loads = true};
    submit(OLD, CLIENT, NUMBER, ROUTE, 0, &cut);
    settle(&cut);
    CHECK(the_route()->state == VSR_ROUTE_WAIT && the_route()->op == 2);
    CHECK(the_route()->lease == VSR_INDEX_NONE);
    CHECK(status(OLD).committed == 1);

    lead(NEW, alone);
    submit(NEW, OTHER, 1, OTHER_ROUTE, 0, &alone);
    check_executed(NEW, OTHER_ROUTE, 2, &alone);
    if (executed)
        submit(NEW, CLIENT, NUMBER, RETRY, 0, &alone);
    else
        submit(NEW, OTHER, 2, RETRY, 0, &alone);
    check_executed(NEW, RETRY, 3, &alone);
    converge(3, &alone);
    checkpoint_at(NEW, 3, &alone);
    checkpoint_at(THIRD, 3, &alone);

    /* OLD's clock stops until it knows the new view: as a primary whose op is
     * old it would answer BUSY. */
    for (unsigned k = 0; status(OLD).view == 0; k++) {
        CHECK(k < 100);
        tick(&waking);
    }
    converge(3, &loading);
    CHECK(status(OLD).checkpoint_op == 3 && protocol(OLD)->clients_stored == 3);
    CHECK(held_loads(&loading) == 1);
    CHECK(reply_to(OLD, ROUTE) == NULL);
}

/* The new primary proposes the request at op, and OLD stores and caches it,
 * uncommitted: no PREPARE_OK of it reaches the primary. */
static void propose_pending(uint64_t op, unsigned variant,
                            const struct policy *policy)
{
    submit(NEW, CLIENT, NUMBER, RETRY + 1, variant, policy);
    settle(policy);
    const struct vsr_log_slot *slot =
        vsr_protocol_log_find(mem_node_core(node(OLD)), op);
    CHECK(slot != NULL && slot->entry.request.client.hi == CLIENT &&
          slot->entry.request.number == NUMBER);
    CHECK(protocol(OLD)->stable_end == op + 1);
    CHECK(status(OLD).committed == op - 1 && status(NEW).committed == op - 1);
    CHECK(reply_to(OLD, ROUTE) == NULL);
}

static void covered_primary(void)
{
    const struct policy open = {0};
    const struct policy loading = {.loads = true};
    cover(false);
    lead(OLD, loading);
    CHECK(held_loads(&loading) == 1);
    const uint64_t end = protocol(OLD)->log_end;
    CHECK(status(OLD).committed == end - 1);

    settle(&open);
    (void)check_reply(OLD, ROUTE, VSR_REPLY_NOT_PRIMARY, &open);
    CHECK(protocol(OLD)->log_end == end);
    CHECK(status(OLD).state == VSR_STATE_NORMAL && status(OLD).primary == OLD);
    CHECK(executions() == 0);

    submit(OLD, CLIENT, NUMBER, RETRY + 1, 0, &open);
    check_executed(OLD, RETRY + 1, end, &open);
    converge(end, &open);
    CHECK(executions() == 1);
}

static void covered_pending(void)
{
    const struct policy open = {0};
    const struct policy loading = {
        .held_to = bit(THIRD), .held_from = bit(OLD), .loads = true};
    const struct policy decided = {.held_to = bit(THIRD),
                                   .held_from = bit(OLD)};
    cover(false);
    propose_pending(4, 0, &loading);
    CHECK(held_loads(&loading) == 1);

    settle(&decided);
    CHECK(reply_to(OLD, ROUTE) == NULL);
    CHECK(the_route()->state == VSR_ROUTE_WAIT && the_route()->op == 4);

    check_executed(OLD, ROUTE, 4, &open);
    check_executed(NEW, RETRY + 1, 4, &open);
    converge(4, &open);
    CHECK(executions() == 1);
}

static void covered_executed(void)
{
    const struct policy open = {0};
    cover(true);
    check_executed(OLD, ROUTE, 3, &open);
    CHECK(executions() == 1);
}

static void holding(unsigned variant)
{
    const struct policy open = {0};
    const struct policy loading = {.requests = true};
    const struct policy apart = {
        .held_to = bit(THIRD), .held_from = bit(OLD), .requests = true};
    const struct policy decided = {.held_to = bit(THIRD),
                                   .held_from = bit(OLD)};
    submit(OLD, CLIENT, NUMBER, ROUTE, 0, &loading);
    settle(&loading);
    CHECK(held_loads(&loading) == 1);
    lead(NEW, loading);
    propose_pending(2, variant, &apart);
    CHECK(held_loads(&loading) == 1);
    CHECK(the_route()->lease != VSR_INDEX_NONE);

    settle(&decided);
    if (variant == 0) {
        CHECK(reply_to(OLD, ROUTE) == NULL);
        CHECK(the_route()->state == VSR_ROUTE_WAIT && the_route()->op == 2);
        check_executed(OLD, ROUTE, 2, &open);
    } else {
        CHECK(reply_to(OLD, ROUTE) != NULL);
        (void)check_reply(OLD, ROUTE, VSR_REPLY_INVALID, &open);
    }
    check_executed(NEW, RETRY + 1, 2, &open);
    CHECK(executions() == 1);
}

static void run(enum scenario scenario)
{
    start();
    switch (scenario) {
    case COVERED_PRIMARY:
        covered_primary();
        break;
    case COVERED_PENDING:
        covered_pending();
        break;
    case COVERED_EXECUTED:
        covered_executed();
        break;
    case HOLDING_MATCH:
        holding(0);
        break;
    case HOLDING_CONFLICT:
        holding(1);
        break;
    }
    mem_cluster_destroy(g.cluster);
}

/* An argument names the one scenario to run. */
int main(int argc, char **argv)
{
    for (int s = COVERED_PRIMARY; s <= HOLDING_CONFLICT; s++)
        if (argc < 2 || argv[1][0] == '0' + s)
            run((enum scenario)s);
    return 0;
}
