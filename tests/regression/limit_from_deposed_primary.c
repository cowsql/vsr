#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"
#include "protocol.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

/* A primary confirms its view with a quorum before it answers LIMIT, which is
 * final for the client (docs/design/core/requests.md "Client routes",
 * docs/design/core/reads.md "Rounds for a LIMIT").
 *
 * Origin: found by reading the code. A primary that was cut off from its group
 * answered LIMIT from its own log and records, though a later view had executed
 * the request.
 *
 * Replica OLD is the primary of view 0, and its CLIENT_ROOM is 0 unless a
 * scenario says otherwise. Each scenario counts the probes sent and looks for
 * a LIMIT after every step. */

enum {
    NODES = 3,
    OLD = 1, /* The primary of view 0. */
    NEW = 2, /* The primary of view 1. */
    TICK = 5,
    CLIENT = 7, /* The new client. */
    OTHER = 8,  /* A client the group knows. */
    BODY = 8,
    COOKIE = 1000
};

struct policy {
    uint64_t cut;     /* Messages from and to these are lost. */
    uint64_t stopped; /* The clocks of these stop. */
    uint64_t frozen;  /* These take no step. */
    uint64_t muted;   /* Heartbeats (PREPARE, COMMIT) of these are lost. */
    uint64_t held;    /* Messages of these types wait in the queue, */
    bool stale;       /* unless they are of an earlier view than OLD's. */
    bool loads;       /* OLD's CLIENT loads wait, */
    bool stores;      /* and so do its STOREs. */
};

static const struct policy open = {0};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint32_t count;
    uint64_t now;
    uint64_t route;
    unsigned probes; /* READ_PROBEs that OLD sent. */
    unsigned sends;  /* All its messages. */
} g;

static uint64_t bit(uint64_t n)
{
    return UINT64_C(1) << n;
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

static bool leads(uint64_t replica)
{
    const struct vsr_status s = status(replica);
    return s.state == VSR_STATE_NORMAL && s.primary == replica;
}

static bool withheld(const struct policy *policy, const struct vsr_op *op)
{
    return (policy->stores && op->type == VSR_OP_STORE) ||
           (policy->loads && op->type == VSR_OP_LOAD &&
            ((const struct vsr_store_read *)op->data)->type == VSR_LOAD_CLIENT);
}

static bool complete(uint64_t replica, size_t index)
{
    const struct vsr_op *op = mem_node_effect(node(replica), index);
    const bool send = replica == OLD && op->type == VSR_OP_SEND;
    const bool probe = send && ((const struct vsr_message *)op->data)->type ==
                                   VSR_MSG_READ_PROBE;
    if (!mem_node_complete(node(replica), index, VSR_IO_OK))
        return false;
    g.sends += send;
    g.probes += probe;
    return true;
}

/* The last reply to a route, or UINT32_MAX. */
static uint32_t answer(uint64_t at, uint64_t route)
{
    for (size_t i = mem_node_replies(node(at)); i > 0; i--) {
        uint64_t answered;
        const struct vsr_reply *reply =
            mem_node_reply(node(at), i - 1, &answered);
        if (answered == route)
            return reply->status;
    }
    return UINT32_MAX;
}

static bool turn(const struct policy *policy)
{
    bool progress = false;
    for (uint64_t r = 1; r <= g.count; r++) {
        struct mem_node *n = node(r);
        if ((policy->frozen & bit(r)) != 0)
            continue;
        const struct mem_step step = mem_node_event(n, NULL);
        (void)status(r);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        progress |= step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0 ||
                    step.result == VSR_AGAIN;
        for (size_t j = 0; j < mem_node_effects(n); j++) {
            if (r == OLD && withheld(policy, mem_node_effect(n, j)))
                continue;
            if (complete(r, j)) {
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
        if ((policy->held & bit(m->type)) != 0 &&
            !(policy->stale && m->view < status(OLD).view))
            continue;
        if ((policy->cut & (bit(to) | bit(m->from))) != 0 ||
            (heartbeat && (policy->muted & bit(m->from)) != 0)) {
            mem_cluster_drop(g.cluster, i);
            progress = true;
            break;
        }
        if (mem_cluster_deliver(g.cluster, i)) {
            progress = true;
            break;
        }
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
    g.now += TICK;
    for (uint64_t r = 1; r <= g.count; r++) {
        if (((policy->stopped | policy->frozen) & bit(r)) != 0)
            continue;
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 1000);
            if (mem_node_time(node(r), g.now).consumed == 1)
                break;
        }
    }
    settle(policy);
}

static void offer(uint64_t at, const struct vsr_event *event)
{
    for (unsigned attempt = 0;; attempt++) {
        CHECK(attempt < 1000);
        if (mem_node_event(node(at), event).consumed == 1)
            return;
    }
}

/* Offers a client's first request, or its next, without running the group. */
static uint64_t submit(uint64_t at, uint64_t client, uint64_t number)
{
    const unsigned char bytes[BODY] = {(unsigned char)client,
                                       (unsigned char)number};
    const struct vsr_span span = {bytes, sizeof(bytes)};
    const struct vsr_blob body = {&span, sizeof(bytes), 1, 0};
    const struct vsr_request rq = {
        {{client, 1}, number}, status(at).epoch, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++g.route, &rq, 1};
    offer(at, &event);
    return g.route;
}

static void client_room(uint64_t at, uint64_t clients)
{
    const struct vsr_event event = {VSR_EVENT_CLIENT_ROOM, 0, clients, NULL, 0};
    offer(at, &event);
}

static void room(uint64_t at, uint64_t entries)
{
    const struct vsr_event event = {VSR_EVENT_ROOM, 0, entries, NULL, 0};
    offer(at, &event);
}

static void start(uint32_t count, uint32_t work)
{
    static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                     {2, VSR_MEMBER_FULL, 0},
                                                     {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership group = {0, members, count, count / 2};
    g.cluster = mem_cluster_create();
    g.count = count;
    g.now = g.route = 0;
    g.probes = g.sends = 0;
    for (uint64_t r = 1; r <= count; r++) {
        struct vsr_options o = mem_options(r, &group);
        if (work != 0)
            o.limits.work_per_step = work;
        g.nodes[r - 1] = mem_cluster_add(g.cluster, &o);
        const struct vsr_event time = {VSR_EVENT_TIME, 0, 0, NULL, 0};
        offer(r, &time);
    }
    settle(&open);
    CHECK(leads(OLD) && protocol(OLD)->log_end == 1);
    client_room(OLD, 0);
}

static void finish(void)
{
    mem_cluster_destroy(g.cluster);
}

static void expect(uint64_t at, uint64_t route, uint32_t expected)
{
    const uint32_t found = answer(at, route);
    if (found != expected)
        fprintf(stderr,
                "replica %" PRIu64 " answered route %" PRIu64
                " with status %" PRIu32 ", not %" PRIu32 "\n",
                at, route, found, expected);
    CHECK(found == expected);
}

/* Mutes each other primary in turn until this replica leads. */
static void lead(uint64_t replica, struct policy policy)
{
    for (unsigned k = 0; !leads(replica); k++) {
        CHECK(k < 400);
        policy.muted = 0;
        for (uint64_t r = 1; r <= g.count; r++)
            if (r != replica && status(r).primary == r)
                policy.muted |= bit(r);
        tick(&policy);
    }
}

/* Runs until the members are NORMAL in one view and applied op. */
static void converge(uint64_t op)
{
    for (unsigned k = 0;; k++) {
        bool done = true;
        for (uint64_t r = 1; r <= g.count; r++) {
            const struct vsr_status s = status(r);
            done = done && s.state == VSR_STATE_NORMAL && s.applied >= op &&
                   s.view == status(OLD).view;
        }
        if (done)
            return;
        CHECK(k < 400);
        tick(&open);
    }
}

/* How often the client's request was executed, by NEW's history. */
static unsigned executions(void)
{
    unsigned count = 0;
    for (uint64_t op = 1; op <= status(NEW).applied; op++)
        count += mem_node_history(node(NEW), op)->request.client.hi == CLIENT;
    return count;
}

/* Ticks until the route that asked at this time is answered: not LIMIT, and
 * BUSY once view_timeout_ns has passed, no earlier. */
static void expect_busy_after(uint64_t route, uint64_t asked,
                              const struct policy *policy)
{
    const struct vsr_options o = mem_options(OLD, &protocol(OLD)->current);
    settle(policy);
    while (g.now + TICK < asked + o.view_timeout_ns) {
        expect(OLD, route, UINT32_MAX);
        tick(policy);
    }
    expect(OLD, route, UINT32_MAX);
    tick(policy);
    expect(OLD, route, VSR_REPLY_BUSY);
}

/* After the cut heals the request has its stored result at every primary. */
static void heal(void)
{
    converge(1);
    CHECK(status(OLD).view != 0);
    lead(NEW, open);
    uint64_t route = submit(NEW, CLIENT, 1);
    settle(&open);
    expect(NEW, route, VSR_REPLY_OK);
    lead(OLD, open);
    converge(1);
    client_room(OLD, 0);
    route = submit(OLD, CLIENT, 1);
    settle(&open);
    expect(OLD, route, VSR_REPLY_OK);
    CHECK(executions() == 1);
}

/* The defect: OLD is cut off, a later view executes the request and its reply
 * is lost, and the client asks OLD again. */
static void deposed(void)
{
    const struct policy cut = {.cut = bit(OLD)};
    start(NODES, 0);
    lead(NEW, cut);
    const uint64_t lost = submit(NEW, CLIENT, 1);
    settle(&cut);
    expect(NEW, lost, VSR_REPLY_OK);
    CHECK(leads(OLD) && status(OLD).view == 0);

    const uint64_t asked = g.now;
    const uint64_t route = submit(OLD, CLIENT, 1);
    expect_busy_after(route, asked, &cut);
    CHECK(leads(OLD) && g.probes != 0);
    heal();
    finish();
}

/* Offers OLD the first message until it is taken. */
static void deliver_first(void)
{
    for (unsigned i = 0; !mem_cluster_deliver(g.cluster, 0); i++) {
        CHECK(i < 100);
        (void)mem_node_event(node(OLD), NULL);
    }
}

static const struct vsr_route *the_route(void)
{
    const struct vsr_protocol *p = protocol(OLD);
    for (uint32_t i = 0; i < 16; i++)
        if (p->routes[i].state != VSR_ROUTE_FREE)
            return &p->routes[i];
    CHECK(false);
    return NULL;
}

/* The client's first attempt asked OLD while it still led, and a later view
 * executes the request before the second, which joins the first one's route.
 * A round that began before the second attempt says nothing about it, whether
 * its acknowledgments are still under way or have confirmed it already and the
 * LIMIT waits to be emitted. */
static void joined(bool decided)
{
    const struct policy away = {
        .cut = bit(OLD), .frozen = bit(OLD), .held = bit(VSR_MSG_READ_ACK)};
    const struct policy acks = {.held = bit(VSR_MSG_READ_ACK)};
    const struct policy cut = {.cut = bit(OLD)};
    start(NODES, 1);
    const uint64_t asked = g.now;
    const uint64_t first = submit(OLD, CLIENT, 1);
    settle(&acks);
    CHECK(g.probes == 2 && mem_cluster_messages(g.cluster) == 2);
    if (decided) {
        while (mem_cluster_messages(g.cluster) != 0)
            deliver_first();
        for (unsigned i = 0; the_route()->state != VSR_ROUTE_REPLY; i++) {
            CHECK(i < 100);
            (void)mem_node_event(node(OLD), NULL);
        }
        CHECK(the_route()->reply == VSR_REPLY_LIMIT);
    }
    /* OLD stands still meanwhile, its clock included. */
    lead(NEW, away);
    const uint64_t lost = submit(NEW, CLIENT, 1);
    settle(&away);
    expect(NEW, lost, VSR_REPLY_OK);
    expect(OLD, first, UINT32_MAX);

    /* Shortly before the first attempt's deadline by OLD's clock. */
    const struct vsr_event late = {VSR_EVENT_TIME, 0, asked + 45, NULL, 0};
    offer(OLD, &late);
    const uint64_t second = submit(OLD, CLIENT, 1);
    while (mem_cluster_messages(g.cluster) != 0)
        deliver_first();
    settle(&cut);
    expect(OLD, second, UINT32_MAX);
    tick(&cut);
    CHECK(g.now >= asked + 50 && g.now < asked + 45 + 50);
    expect(OLD, second, VSR_REPLY_BUSY); /* The first attempt's deadline. */
    expect(OLD, first, UINT32_MAX);
    heal();
    finish();
}

/* A healthy group: LIMIT after one round, without an entry. */
static void healthy(void)
{
    start(NODES, 0);
    room(OLD, 0);
    uint64_t route = submit(OLD, CLIENT, 1);
    settle(&open);
    expect(OLD, route, VSR_REPLY_LIMIT);
    CHECK(g.probes == 2);
    for (uint64_t r = 1; r <= NODES; r++)
        CHECK(protocol(r)->log_end == 1);

    /* And with the view established. */
    room(OLD, UINT64_MAX);
    client_room(OLD, 1);
    route = submit(OLD, OTHER, 1);
    settle(&open);
    expect(OLD, route, VSR_REPLY_OK);
    CHECK(g.probes == 2);
    route = submit(OLD, CLIENT, 2);
    settle(&open);
    expect(OLD, route, VSR_REPLY_LIMIT);
    CHECK(g.probes == 4 && protocol(OLD)->log_end == 2);

    /* Each route needs a round that starts after it asked. */
    const struct policy acks = {.held = bit(VSR_MSG_READ_ACK)};
    route = submit(OLD, CLIENT, 3);
    settle(&acks);
    const uint64_t later = submit(OLD, CLIENT + 10, 1);
    settle(&acks);
    CHECK(g.probes == 6 && mem_cluster_messages(g.cluster) == 2);
    const struct policy probes = {.held = bit(VSR_MSG_READ_PROBE)};
    settle(&probes);
    expect(OLD, route, VSR_REPLY_LIMIT);
    expect(OLD, later, UINT32_MAX);
    settle(&open);
    expect(OLD, later, VSR_REPLY_LIMIT);
    CHECK(g.probes == 8);
    finish();
}

/* A group of one confirms alone. */
static void single(void)
{
    start(1, 0);
    const uint64_t route = submit(OLD, CLIENT, 1);
    settle(&open);
    expect(OLD, route, VSR_REPLY_LIMIT);
    CHECK(g.sends == 0);
    CHECK(protocol(OLD)->log_end == 1);
    finish();
}

/* A place that came while the round was under way is taken. Then the route
 * waits for an entry's room like any other, its deadline gone. */
static void place(void)
{
    const struct policy acks = {.held = bit(VSR_MSG_READ_ACK)};
    start(NODES, 0);
    room(OLD, 0);
    const uint64_t route = submit(OLD, CLIENT, 1);
    settle(&acks);
    expect(OLD, route, UINT32_MAX);
    client_room(OLD, 1);
    for (unsigned i = 0; i < 20; i++)
        tick(&acks);
    expect(OLD, route, UINT32_MAX);
    CHECK(g.probes == 2);
    room(OLD, 1);
    settle(&open);
    expect(OLD, route, VSR_REPLY_OK);
    finish();
}

/* Acknowledgments from before OLD was deposed confirm nothing once it leads
 * again. */
static void earlier_view(void)
{
    const struct policy acks = {.held = bit(VSR_MSG_READ_ACK)};
    const struct policy stale = {.held = bit(VSR_MSG_READ_ACK), .stale = true};
    start(NODES, 0);
    const uint64_t first = submit(OLD, CLIENT, 1);
    settle(&acks);
    CHECK(g.probes == 2);
    lead(NEW, acks);
    settle(&acks);
    CHECK(answer(OLD, first) != VSR_REPLY_LIMIT);
    lead(OLD, acks);
    CHECK(mem_cluster_messages(g.cluster) >= 2);
    client_room(OLD, 0);
    const unsigned before = g.probes;
    const uint64_t second = submit(OLD, CLIENT, 1);
    settle(&stale);
    CHECK(g.probes == before + 2);
    CHECK(mem_cluster_messages(g.cluster) == 2);
    expect(OLD, second, UINT32_MAX);
    settle(&open);
    expect(OLD, second, VSR_REPLY_LIMIT);
    finish();
}

/* A linearizable read that waits for the view's first entry isn't granted by
 * the round of a LIMIT. */
static void reads_wait(void)
{
    const struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE,
                                             VSR_READ_LINEARIZABLE, 0};
    const struct vsr_event read = {VSR_EVENT_READ, 0, COOKIE, &barrier, 1};
    start(NODES, 0);
    room(OLD, 0);
    offer(OLD, &read);
    settle(&open);
    const uint64_t route = submit(OLD, CLIENT, 1);
    settle(&open);
    expect(OLD, route, VSR_REPLY_LIMIT);
    CHECK(g.probes == 2 && mem_node_reads(node(OLD)) == 0);
    CHECK(answer(OLD, COOKIE) == UINT32_MAX && protocol(OLD)->log_end == 1);
    room(OLD, 1);
    settle(&open);
    CHECK(mem_node_reads(node(OLD)) == 1 && protocol(OLD)->log_end == 2);
    CHECK(g.probes == 4);
    finish();
}

/* A primary that waits for its disk or its quorum answers BUSY, without a
 * round: to a route that was loading when the flag was set, and at once to one
 * whose round was under way. */
static void stands_aside(bool disk, bool asked)
{
    const uint32_t flag = disk ? VSR_WAITING_STORE : VSR_WAITING_QUORUM;
    struct policy policy = {.held =
                                bit(VSR_MSG_PREPARE_OK) | bit(VSR_MSG_READ_ACK),
                            .stores = disk};
    start(NODES, 0);
    client_room(OLD, 1);
    (void)submit(OLD, OTHER, 1);
    for (unsigned k = 0; k < 8; k++)
        tick(&policy);
    policy.loads = !asked;
    const uint64_t route = submit(OLD, CLIENT, 1);
    settle(&policy);
    CHECK(status(OLD).waiting == 0);
    CHECK(g.probes == (asked ? 2 : 0));
    for (unsigned k = 0; status(OLD).waiting == 0; k++) {
        CHECK(k < 4);
        expect(OLD, route, UINT32_MAX);
        tick(&policy);
    }
    CHECK(status(OLD).waiting == flag && leads(OLD));
    const unsigned before = g.probes;
    policy.loads = false;
    settle(&policy);
    expect(OLD, route, VSR_REPLY_BUSY);
    CHECK(g.probes == before && (asked || before == 0));
    finish();
}

/* The route's deadline is among the step's, so a host that sleeps until then
 * answers in time. */
static void reported(void)
{
    const struct policy alone = {.cut = bit(OLD)};
    const uint64_t times[] = {50, 52, 53};
    start(NODES, 0);
    const struct vsr_event asked = {VSR_EVENT_TIME, 0, 3, NULL, 0};
    offer(OLD, &asked);
    const uint64_t route = submit(OLD, CLIENT, 1);
    settle(&alone);
    for (unsigned i = 0; i < 3; i++) {
        const struct vsr_event time = {VSR_EVENT_TIME, 0, times[i], NULL, 0};
        offer(OLD, &time);
        settle(&alone);
        expect(OLD, route, i < 2 ? UINT32_MAX : VSR_REPLY_BUSY);
        if (i == 0)
            CHECK(mem_node_event(node(OLD), NULL).deadline == 53);
    }
    finish();
}

/* An argument names the one scenario to run. */
int main(int argc, char **argv)
{
    for (int s = 0; s < 13; s++) {
        if (argc >= 2 && argv[1][0] != 'a' + s)
            continue;
        switch (s) {
        case 0:
            deposed();
            break;
        case 1:
        case 2:
            joined(s == 2);
            break;
        case 3:
            healthy();
            break;
        case 4:
            single();
            break;
        case 5:
            place();
            break;
        case 6:
            earlier_view();
            break;
        case 7:
            reads_wait();
            break;
        case 8:
            reported();
            break;
        default:
            stands_aside((s & 1) != 0, (s & 2) != 0);
            break;
        }
    }
    return 0;
}
