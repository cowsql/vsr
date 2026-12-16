#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>

/* Regression for a client load that reads a RESTORE before it is safe, found
 * by reading the code.
 *
 * In durable mode a RESTORE is readable once its STORE completes and safe only
 * once a SYNC covers it. A route's load names the stored revision, but the op
 * of the record it returns is checked against the safe commitment. A route
 * that loaded between the two read the restored base, found a record above
 * the commitment, and fenced a healthy replica with VSR_FAILURE_STORAGE.
 *
 * No route now loads, and no executed reply is emitted, while a RESTORE is
 * outstanding and not yet safe. In both scenarios node 1 answers client 7's
 * requests 1..2 and applies request 3, whose record load is held. It drops out,
 * nodes 2 and 3 execute request 4 and checkpoint past it, and node 1 rejoins
 * through a checkpoint fetch. The RESTORE's STORE completes, its SYNC is held,
 * and then the record load completes:
 *
 * - RETRIED: with VSR_IO_RETRY. The route must wait for the SYNC instead of
 *   loading from the restored revision.
 * - ANSWERED: with the record it read before the RESTORE. The route decides an
 *   EXECUTED reply that the stored revision no longer backs, and must hold it.
 *
 * Once the SYNC completes, node 1 must answer request 3 as stale from the
 * restored base. */

enum { NODES = 3, OLD_PRIMARY = 1, NEW_PRIMARY = 2, THIRD = 3, CLIENT = 7 };

enum scenario { RETRIED, ANSWERED };

/* What the scenario withholds from node 1. */
struct policy {
    bool isolated; /* Its messages are dropped and its clock stands still. */
    bool loads;    /* Its route loads wait. */
    bool fetches;  /* Its checkpoint fetches wait. */
    bool restore;  /* A SYNC that would make its RESTORE safe waits. */
};

struct group {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint64_t restore; /* The sequence of node 1's RESTORE; zero before it. */
    size_t early;     /* Route loads node 1 had in a turn under a held SYNC. */
};

static struct vsr_options options(uint64_t replica,
                                  const struct vsr_membership *group)
{
    struct vsr_options o = mem_options(replica, group);
    o.durability = VSR_DURABLE; /* A replicated store is safe once stored. */
    o.limits.work_per_step = 1;
    return o;
}

static struct mem_node *node(struct group *g, uint64_t replica)
{
    return g->nodes[replica - 1];
}

static struct vsr_status status(struct group *g, uint64_t replica)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node(g, replica)), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool route_load(const struct vsr_op *op)
{
    if (op->type != VSR_OP_LOAD)
        return false;
    const uint32_t type = ((const struct vsr_store_read *)op->data)->type;
    return type == VSR_LOAD_CLIENT || type == VSR_LOAD_REQUEST;
}

static bool held(const struct group *g, const struct policy *policy,
                 const struct vsr_op *op)
{
    return (policy->loads && route_load(op)) ||
           (policy->fetches && op->type == VSR_OP_SNAPSHOT_FETCH) ||
           (policy->restore && op->type == VSR_OP_SYNC && g->restore != 0 &&
            op->arg >= g->restore);
}

static void observe_restore(struct group *g)
{
    struct mem_node *n = node(g, OLD_PRIMARY);
    for (size_t i = 0; i < mem_node_effects(n); i++) {
        const struct vsr_op *op = mem_node_effect(n, i);
        if (op->type != VSR_OP_STORE)
            continue;
        const struct vsr_store *store = op->data;
        for (uint32_t j = 0; j < store->count; j++)
            if (store->changes[j].type == VSR_STORE_RESTORE_CHECKPOINT)
                g->restore = store->sequence;
    }
}

static size_t fetches(struct mem_node *n)
{
    size_t count = 0;
    for (size_t i = 0; i < mem_node_effects(n); i++)
        count += mem_node_effect(n, i)->type == VSR_OP_SNAPSHOT_FETCH;
    return count;
}

static size_t route_loads(struct mem_node *n)
{
    size_t count = 0;
    for (size_t i = 0; i < mem_node_effects(n); i++)
        count += route_load(mem_node_effect(n, i));
    return count;
}

static bool turn(struct group *g, const struct policy *policy)
{
    bool progress = false;
    for (uint64_t replica = 1; replica <= NODES; replica++) {
        struct mem_node *n = node(g, replica);
        const struct mem_step step = mem_node_event(n, NULL);
        (void)status(g, replica);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        progress |= step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
        if (replica == OLD_PRIMARY) {
            observe_restore(g);
            if (policy->restore && !policy->loads)
                g->early += route_loads(n);
        }
        for (size_t j = 0; j < mem_node_effects(n); j++) {
            if (replica == OLD_PRIMARY &&
                held(g, policy, mem_node_effect(n, j)))
                continue;
            if (mem_node_complete(n, j, VSR_IO_OK)) {
                progress = true;
                break;
            }
        }
    }
    if (mem_cluster_messages(g->cluster) != 0) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(g->cluster, 0, &to);
        if (policy->isolated &&
            (to == OLD_PRIMARY || message->from == OLD_PRIMARY)) {
            mem_cluster_drop(g->cluster, 0);
            progress = true;
        } else if (mem_cluster_deliver(g->cluster, 0)) {
            progress = true;
        }
    }
    mem_cluster_check(g->cluster);
    return progress;
}

/* Runs until nothing is runnable; held effects do not count as progress. */
static void settle(struct group *g, const struct policy *policy)
{
    for (unsigned t = 0; t < 100000; t++)
        if (!turn(g, policy))
            return;
    CHECK(false);
}

static void tick(struct group *g, const struct policy *policy)
{
    settle(g, policy);
    g->now += 5;
    for (uint64_t replica = 1; replica <= NODES; replica++) {
        if (policy->isolated && replica == OLD_PRIMARY)
            continue;
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(node(g, replica), g->now).consumed == 1)
                break;
        }
    }
    settle(g, policy);
}

static void submit(struct group *g, const struct policy *policy,
                   uint64_t primary, uint64_t number)
{
    unsigned char bytes[8];
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (unsigned char)(number + i);
    const struct vsr_span span = {bytes, sizeof(bytes)};
    const struct vsr_blob body = {&span, sizeof(bytes), 1, 0};
    const struct vsr_request request = {
        {{CLIENT, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, number, &request, 1};
    for (unsigned attempt = 0;; attempt++) {
        CHECK(attempt < 1000);
        if (mem_node_event(node(g, primary), &event).consumed == 1)
            return;
        (void)turn(g, policy);
    }
}

static bool converged(struct group *g, const struct policy *policy,
                      uint64_t committed)
{
    for (uint64_t replica = 1; replica <= NODES; replica++) {
        const struct vsr_status current = status(g, replica);
        if (policy->isolated && replica == OLD_PRIMARY)
            continue;
        if (current.state != VSR_STATE_NORMAL ||
            current.committed < committed || current.applied < committed)
            return false;
    }
    return true;
}

static void converge(struct group *g, const struct policy *policy,
                     uint64_t committed)
{
    for (unsigned round = 0; round < 200 && !converged(g, policy, committed);
         round++)
        tick(g, policy);
    CHECK(converged(g, policy, committed));
}

static void checkpoint_at(struct group *g, const struct policy *policy,
                          uint64_t replica, uint64_t op)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(node(g, replica), &event).consumed == 1);
    for (unsigned round = 0;
         round < 200 && status(g, replica).checkpoint_op != op; round++)
        tick(g, policy);
    CHECK(status(g, replica).checkpoint_op == op);
}

/* The position of the only route load, which is a CLIENT load. */
static size_t client_load(struct mem_node *n)
{
    CHECK(route_loads(n) == 1);
    for (size_t i = 0; i < mem_node_effects(n); i++) {
        const struct vsr_op *op = mem_node_effect(n, i);
        if (route_load(op)) {
            const struct vsr_store_read *read = op->data;
            CHECK(read->type == VSR_LOAD_CLIENT);
            return i;
        }
    }
    CHECK(false);
    return 0;
}

/* Node 1's RESTORE is stored, and so readable, but no SYNC covers it. */
static void check_window(struct group *g)
{
    const struct vsr_status current = status(g, OLD_PRIMARY);
    CHECK(g->restore != 0);
    CHECK(current.stored_sequence >= g->restore);
    CHECK(current.durable_sequence < g->restore);
    CHECK(current.committed == 3);
    CHECK(mem_node_replies(node(g, OLD_PRIMARY)) == 2);
}

static void run(enum scenario scenario)
{
    const struct policy open = {0};
    const struct policy holding = {.loads = true};
    const struct policy alone = {.isolated = true, .loads = true};
    const struct policy rejoining = {.loads = true, .fetches = true};
    const struct policy restoring = {.loads = true, .restore = true};
    const struct policy window = {.restore = true};
    struct group g = {mem_cluster_create(), {0}, 0, 0, 0};
    struct vsr_member members[] = {{OLD_PRIMARY, VSR_MEMBER_FULL, 0},
                                   {NEW_PRIMARY, VSR_MEMBER_FULL, 0},
                                   {THIRD, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership group = {0, members, NODES, 1};
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options o = options(i + 1, &group);
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(g.nodes[i], 0).consumed == 1)
                break;
        }
    }
    struct mem_node *old = node(&g, OLD_PRIMARY);
    settle(&g, &open);
    CHECK(status(&g, OLD_PRIMARY).primary == OLD_PRIMARY);
    for (uint64_t i = 1; i <= 2; i++) {
        submit(&g, &open, OLD_PRIMARY, i);
        converge(&g, &open, i);
    }
    CHECK(mem_node_replies(old) == 2);

    /* Request 3 commits and applies everywhere. Once node 1 has applied it,
     * the load of the completed record that decides its reply is held. */
    submit(&g, &open, OLD_PRIMARY, 3);
    for (unsigned t = 0; t < 100000 && status(&g, OLD_PRIMARY).applied < 3; t++)
        (void)turn(&g, &open);
    CHECK(status(&g, OLD_PRIMARY).applied == 3);
    converge(&g, &holding, 3);
    CHECK(mem_node_replies(old) == 2);
    const size_t load = client_load(old);
    if (scenario == ANSWERED)
        CHECK(mem_node_execute(old, load, VSR_IO_OK));

    /* Without node 1, the others elect a new view, execute request 4, and
     * checkpoint past it, so the restored client base names request 4. */
    for (unsigned round = 0; round < 400; round++) {
        const struct vsr_status current = status(&g, NEW_PRIMARY);
        if (current.state == VSR_STATE_NORMAL && current.primary == NEW_PRIMARY)
            break;
        tick(&g, &alone);
    }
    CHECK(status(&g, NEW_PRIMARY).primary == NEW_PRIMARY);
    submit(&g, &alone, NEW_PRIMARY, 4);
    converge(&g, &alone, 4);
    checkpoint_at(&g, &alone, NEW_PRIMARY, 4);
    checkpoint_at(&g, &alone, THIRD, 4);

    /* Node 1 rejoins and fetches the checkpoint. Its RESTORE is stored, and
     * the SYNC that would make it safe is held. */
    for (unsigned round = 0; round < 400 && fetches(old) == 0; round++)
        tick(&g, &rejoining);
    CHECK(fetches(old) == 1);
    CHECK(g.restore == 0);
    settle(&g, &restoring);
    check_window(&g);

    /* The route's load completes inside the window, and the route issues no
     * other. One it did issue would complete in the same turn. */
    CHECK(mem_node_complete(old, client_load(old),
                            scenario == RETRIED ? VSR_IO_RETRY : VSR_IO_OK));
    tick(&g, &window);
    check_window(&g);
    CHECK(g.early == 0);

    /* The SYNC completes: the route starts again from the restored base. */
    converge(&g, &open, 4);
    CHECK(mem_node_replies(old) == 3);
    const struct vsr_reply *reply = mem_node_reply(old, 2, NULL);
    CHECK(reply->request.number == 3);
    CHECK(reply->status == VSR_REPLY_STALE_REQUEST);
    CHECK((reply->flags & VSR_REPLY_EXECUTED) == 0);
    submit(&g, &open, NEW_PRIMARY, 5);
    converge(&g, &open, 5);
    CHECK(mem_node_checksum(old) == mem_node_checksum(node(&g, NEW_PRIMARY)));
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    run(RETRIED);
    run(ANSWERED);
    return 0;
}
