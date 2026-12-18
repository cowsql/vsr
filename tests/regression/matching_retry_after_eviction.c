#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"
#include "protocol.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

/* A route's request is compared only with an entry of its own request number
 * (docs/design/core/requests.md "Client routes", reply rule 3).
 *
 * Origin: found by reading decide_route, not by a run. Its merge kept the last
 * log-cache entry of the client as the one to compare contents with, even
 * when the client cache then raised the latest known request past that entry.
 * The route's request n was compared with the cached n - 1, differed from it
 * by its number alone, and got INVALID though its contents matched.
 *
 * The schedule, over three full members with eight log-cache slots and a
 * payload budget just above the minimum:
 *
 * 1. Replica OLD, the primary of view 0, commits requests 1 to 3 of CLIENT at
 *    ops 1 to 3 and routes its request n = 4. The route's REQUEST load,
 *    issued while the store ends at op 3, stays outstanding.
 * 2. OLD's heartbeats are lost and the backups call view 1. Nothing is
 *    truncated, so the route survives, and OLD is a backup with n - 1 cached.
 * 3. The new primary proposes one request of each of five other clients at
 *    ops 4 to 8, then n, sent to it as a retry, at op 9. OLD admits and
 *    stores them, so its client cache knows n. Op 9 takes cache slot 0, and
 *    n - 1 is in slot 2.
 * 4. Requests too large for OLD's free payload budget are refused, and each
 *    refusal releases the lowest stored cache slot. The first releases op 9.
 * 5. The REQUEST load completes from the revision it named, without n, and
 *    the route is decided. No entry of n is at hand, so it waits for op 9,
 *    which the client cache names.
 * 6. Everything held is released, op 9 commits, and the route answers OK and
 *    EXECUTED at op 9. Before the fix, step 5 answered INVALID. */

enum {
    NODES = 3,
    OLD = 1,             /* The primary of view 0. */
    CLIENT = 7,          /* The route's client. */
    OTHER = 8,           /* The first of the other clients. */
    OTHERS = 5,          /* Their requests, one each, proposed before n. */
    NUMBER = 4,          /* n, the route's request. */
    OP = 3 + OTHERS + 1, /* n's op. */
    BODY = 8,            /* Bytes of each request that is taken. */
    CACHE = 8,           /* log_cache_entries */
    CLIENTS = 16,        /* client_cache_entries */
    COMMAND = 32,        /* command_bytes, and the body of a refused request */
    BUDGET = 160,        /* pinned_payload_bytes; these limits need 154. */
    ROUTE = 100,         /* OLD's route for n. */
    RETRY = 200,         /* The new primary's route for n. */
    OTHER_ROUTE = 300,
    REFUSED_ROUTE = 400
};

struct policy {
    uint64_t muted;     /* Heartbeats (PREPARE, COMMIT) of these are lost. */
    uint64_t held_to;   /* Messages to these replicas wait in the queue. */
    uint64_t held_from; /* Messages from these replicas wait in the queue. */
    uint64_t held_load; /* REQUEST loads of these replicas stay outstanding. */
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
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static const struct vsr_protocol *protocol(uint64_t replica)
{
    return vsr_protocol_const(mem_node_core(node(replica)));
}

/* The request number of op in the replica's log cache, or 0 if it isn't
 * cached. */
static uint64_t cached(uint64_t replica, uint64_t op)
{
    const struct vsr_log_slot *slot =
        vsr_protocol_log_find(mem_node_core(node(replica)), op);
    return slot == NULL ? 0 : slot->entry.request.number;
}

/* CLIENT's latest request number in the replica's client cache, or 0. */
static uint64_t client_latest(uint64_t replica)
{
    for (uint32_t i = 0; i < CLIENTS; i++) {
        const struct vsr_client_slot *slot = &protocol(replica)->clients[i];
        if (slot->id.hi == CLIENT)
            return slot->request;
    }
    return 0;
}

static uint64_t stored_end(uint64_t replica)
{
    const struct mem_store *store = mem_node_store(node(replica));
    return mem_store_recovered(store, mem_store_readable(store))->log_end;
}

static bool request_load(const struct vsr_op *op)
{
    return op->type == VSR_OP_LOAD &&
           ((const struct vsr_store_read *)op->data)->type == VSR_LOAD_REQUEST;
}

static size_t request_loads(uint64_t replica)
{
    size_t count = 0;
    for (size_t j = 0; j < mem_node_effects(node(replica)); j++)
        count += request_load(mem_node_effect(node(replica), j));
    return count;
}

/* One scheduler turn: every replica polls once and completes one effect, then
 * the first message that isn't held is offered. */
static bool turn(const struct policy *policy)
{
    bool progress = false;
    for (uint64_t r = 1; r <= NODES; r++) {
        struct mem_node *n = node(r);
        const struct mem_step step = mem_node_event(n, NULL);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        progress |= step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
        for (size_t j = 0; j < mem_node_effects(n); j++) {
            if ((policy->held_load & bit(r)) != 0 &&
                request_load(mem_node_effect(n, j)))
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
        if ((policy->muted & bit(m->from)) != 0 &&
            (m->type == VSR_MSG_PREPARE || m->type == VSR_MSG_COMMIT)) {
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

static void tick(const struct policy *policy)
{
    settle(policy);
    g.now += 5;
    for (uint64_t r = 1; r <= NODES; r++)
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(node(r), g.now).consumed == 1)
                break;
        }
    settle(policy);
}

/* Offers a request of size bytes, false if it is refused. Its contents follow
 * from the client and the number alone, so a retry matches. */
static bool request(uint64_t at, uint64_t client, uint64_t number,
                    uint64_t route, uint64_t size)
{
    unsigned char bytes[COMMAND];
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (unsigned char)(16 * client + number + i);
    const struct vsr_span span = {bytes, size};
    const struct vsr_blob body = {&span, size, 1, 0};
    const struct vsr_request rq = {
        {{client, 1}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, route, &rq, 1};
    const struct mem_step step = mem_node_event(node(at), &event);
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    return step.consumed == 1;
}

static void submit(uint64_t at, uint64_t client, uint64_t number,
                   uint64_t route, const struct policy *policy)
{
    for (unsigned attempt = 0; !request(at, client, number, route, BODY);
         attempt++) {
        CHECK(attempt < 1000);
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

/* Runs until the route is answered OK and EXECUTED at op. */
static void check_executed(uint64_t at, uint64_t route, uint64_t op,
                           const struct policy *policy)
{
    const struct vsr_reply *reply;
    for (unsigned k = 0; (reply = reply_to(at, route)) == NULL; k++) {
        CHECK(k < 100);
        tick(policy);
    }
    if (reply->status != VSR_REPLY_OK)
        fprintf(stderr,
                "replica %" PRIu64 " answered request %" PRIu64
                " with status %" PRIu32 "\n",
                at, reply->request.number, reply->status);
    CHECK(reply->status == VSR_REPLY_OK);
    CHECK((reply->flags & VSR_REPLY_EXECUTED) != 0);
    CHECK(reply->op == op);
}

/* Delivers the PREPAREs queued for a replica, in order. */
static void deliver_prepares(uint64_t to, const struct policy *policy)
{
    for (unsigned attempt = 0;; attempt++) {
        CHECK(attempt < 100);
        size_t i = 0;
        for (; i < mem_cluster_messages(g.cluster); i++) {
            uint64_t target;
            const struct vsr_message *m =
                mem_cluster_message(g.cluster, i, &target);
            if (target == to && m->type == VSR_MSG_PREPARE)
                break;
        }
        if (i == mem_cluster_messages(g.cluster))
            return;
        (void)mem_cluster_deliver(g.cluster, i);
        settle(policy);
    }
}

static void start(void)
{
    static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                     {2, VSR_MEMBER_FULL, 0},
                                                     {3, VSR_MEMBER_FULL, 0}};
    static const struct vsr_membership group = {0, members, NODES, 1};
    g.cluster = mem_cluster_create();
    for (uint64_t r = 1; r <= NODES; r++) {
        struct vsr_options o = mem_options(r, &group);
        struct vsr_limits *l = &o.limits;
        l->input_leases = 32;
        l->transfers = 1;
        l->log_cache_entries = CACHE;
        l->client_cache_entries = CLIENTS;
        l->batch_entries = 1;
        l->command_bytes = COMMAND;
        l->result_bytes = 18;
        l->manifest_bytes = 8;
        l->message_bytes = COMMAND + 8;
        l->pinned_payload_bytes = BUDGET;
        g.nodes[r - 1] = mem_cluster_add(g.cluster, &o);
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(node(r), 0).consumed == 1)
                break;
        }
    }
}

int main(void)
{
    const struct policy open = {0};
    const struct policy loading = {.held_load = bit(OLD)};
    const struct policy muted = {.muted = bit(OLD), .held_load = bit(OLD)};
    start();
    settle(&open);
    CHECK(status(OLD).primary == OLD);

    /* 1. The route's REQUEST load is issued before n exists. */
    for (uint64_t i = 1; i < NUMBER; i++) {
        submit(OLD, CLIENT, i, i, &open);
        check_executed(OLD, i, i, &open);
    }
    submit(OLD, CLIENT, NUMBER, ROUTE, &loading);
    settle(&loading);
    CHECK(request_loads(OLD) == 1);

    /* 2. OLD becomes a backup, and nothing is truncated. */
    const uint64_t generation = protocol(OLD)->history_generation;
    for (unsigned k = 0; status(2).view == 0; k++) {
        CHECK(k < 100);
        tick(&muted);
    }
    for (unsigned k = 0; status(OLD).view != status(2).view ||
                         status(OLD).state != VSR_STATE_NORMAL;
         k++) {
        CHECK(k < 100);
        tick(&loading);
    }
    const uint64_t primary = status(OLD).primary;
    CHECK(primary != OLD && status(primary).state == VSR_STATE_NORMAL);
    CHECK(protocol(OLD)->history_generation == generation);

    /* 3. OLD stores n, uncommitted: no PREPARE_OK reaches the primary. */
    const uint64_t third = 1 + 2 + 3 - OLD - primary;
    const struct policy apart = {.held_to = bit(OLD) | bit(third),
                                 .held_from = bit(OLD),
                                 .held_load = bit(OLD)};
    for (uint64_t i = 0; i < OTHERS; i++)
        submit(primary, OTHER + i, 1, OTHER_ROUTE + i, &apart);
    submit(primary, CLIENT, NUMBER, RETRY, &apart);
    settle(&apart);
    deliver_prepares(OLD, &apart);
    CHECK(stored_end(OLD) == OP + 1 && status(OLD).committed == NUMBER - 1);
    CHECK(cached(OLD, OP) == NUMBER && cached(OLD, NUMBER - 1) == NUMBER - 1);

    /* 4. Pressure evicts n and leaves n - 1. */
    for (uint64_t k = 0; cached(OLD, OP) != 0; k++) {
        CHECK(k < CACHE);
        CHECK(!request(OLD, OTHER + OTHERS + k, 1, REFUSED_ROUTE + k, COMMAND));
        settle(&apart);
    }
    CHECK(cached(OLD, NUMBER - 1) == NUMBER - 1);
    CHECK(client_latest(OLD) == NUMBER);
    CHECK(request_loads(OLD) == 1 && reply_to(OLD, ROUTE) == NULL);

    /* 5. The route is decided from the older revision and the caches. */
    const struct policy decided = {.held_to = apart.held_to,
                                   .held_from = apart.held_from};
    settle(&decided);
    CHECK(request_loads(OLD) == 0);

    /* 6. Both attempts of n are answered by its one execution. */
    check_executed(OLD, ROUTE, OP, &open);
    check_executed(primary, RETRY, OP, &open);
    mem_cluster_destroy(g.cluster);
    return 0;
}
