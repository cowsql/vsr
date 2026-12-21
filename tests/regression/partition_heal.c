#include "config.h"

#include "lib/check.h"
#include "lib/io_world.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>

/* The Jepsen partition stall motivates a quorum-level timing regression
 * (decisions/peer-retransmission-bound). Compare a surviving carrier with
 * one the outage resets, using real engines and simulated byte delivery. */
#define REPLICAS 2u /* Both replicas are needed for quorum. */
#define PATH_NS IOW_MS
#define DISK_NS UINT64_C(100000)
#define SURVIVAL_CUT_NS (3410 * IOW_MS)
#define RTO_BOUND_NS (1000 * IOW_MS)
/* Held bytes arrive at retry; budget for the healthy reverse leg, stores and
 * fixture scheduling. There is no election or client resubmission. */
#define COMMIT_ALLOWANCE_NS (5 * PATH_NS)
#define RESET_AFTER_NS (14400 * IOW_MS) /* Representative Linux threshold. */
#define DIAL_TIMEOUT_NS (40 * IOW_MS)
#define BACKOFF_NS (20 * IOW_MS)
#define HANDSHAKE_ALLOWANCE_NS (4 * PATH_NS) /* CONNECT and the two HELLOs. */

static struct {
    struct iow_app *primary;
    struct vsr_request_id id;
    uint64_t route;
    uint64_t op;
    uint64_t at;
} reply_seen;

static void on_reply(struct iow_app *app, uint64_t route,
                     const struct vsr_reply *reply)
{
    uint64_t digest;

    CHECK(reply_seen.at == 0 && app == reply_seen.primary &&
          route == reply_seen.route);
    CHECK(reply->request.client.hi == reply_seen.id.client.hi &&
          reply->request.client.lo == reply_seen.id.client.lo &&
          reply->request.number == reply_seen.id.number);
    CHECK(reply->status == VSR_REPLY_OK);
    CHECK((reply->flags & VSR_REPLY_EXECUTED) != 0);
    CHECK(reply->result.code == 0);
    /* The harness already checked the digest if present. Require the
     * matching application history to exist at the reply's timestamp. */
    CHECK(iow_history_at(app->options.core.cluster, reply->op, &digest));
    reply_seen.op = reply->op;
    reply_seen.at = iow_now();
}

static void submit(struct iow_app *app, uint64_t number)
{
    reply_seen.primary = app;
    reply_seen.id = (struct vsr_request_id){iow_client(1), number};
    reply_seen.op = reply_seen.at = 0;
    reply_seen.route = iow_request(app, 1, number);
}

static bool answered(void *ctx)
{
    (void)ctx;
    return reply_seen.at != 0;
}

static bool all_applied(void *ctx)
{
    return iow_group_applied(ctx, reply_seen.op);
}

static struct vsr_io_node_status peer_status(const struct iow_node *n)
{
    struct vsr_io_node_status s;

    CHECK(vsr_io_node_status(n->io, REPLICAS - n->index, &s) == VSR_OK);
    return s;
}

static bool pair_linked(void *ctx)
{
    (void)ctx;
    return peer_status(&iow.node[0]).state == VSR_IO_NODE_LINKED &&
           peer_status(&iow.node[1]).state == VSR_IO_NODE_LINKED;
}

static struct iow_group warm(bool survive)
{
    const struct vsr_id cluster = iow_cluster(1);
    const struct vsr_sim_faults faults = {
        .network = {.delay_min_ns = PATH_NS,
                    .delay_max_ns = PATH_NS,
                    .stall_reset_ns = RESET_AFTER_NS,
                    .connect_timeout_ns = 1000 * IOW_MS,
                    .partition_retransmit = survive},
        .disk = {.latency_min_ns = DISK_NS,
                 .latency_max_ns = DISK_NS,
                 .fsync_min_ns = DISK_NS,
                 .fsync_max_ns = DISK_NS}};
    struct iow_group g = {.count = REPLICAS};

    iow_open_sim(REPLICAS, 1, &faults);
    iow.durability = VSR_REPLICATED;
    iow.reply = on_reply;
    iow.view_timeout_ns = 30000 * IOW_MS;
    iow.retry_ns = 100 * IOW_MS;
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        struct vsr_io_options options = iow_engine_options(&iow.node[i]);

        options.connect_backoff_ns = BACKOFF_NS;
        options.dial_timeout_ns = DIAL_TIMEOUT_NS;
        iow_node_open_with(i, &options);
    }
    /* Warm a single carrier, not two competing dials. */
    iow_authorize(cluster, 2, 2);
    CHECK(iow_run_until(pair_linked, NULL, 1000 * IOW_MS));
    iow_authorize(cluster, 1, 1);
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        /* No background backup traffic starts a reverse retry clock in the
         * survival cut. On reset the primary can renew demand on its own. */
        iow.heartbeat_ns = (survive || i == 1 ? 5000 : 500) * IOW_MS;
        g.apps[i] = iow_attach(&iow.node[i], 0, cluster, i + 1, REPLICAS,
                               VSR_START_NEW);
    }
    CHECK(iow_run_until(iow_group_normal, &g, 1000 * IOW_MS));
    CHECK(iow_group_primary(&g) == g.apps[0]);
    submit(g.apps[0], 1);
    CHECK(iow_run_until(answered, NULL, 1000 * IOW_MS));
    CHECK(iow_run_until(all_applied, &g, 1000 * IOW_MS));
    iow_run_for(4 * PATH_NS); /* Drain the warmup's traffic and ACKs. */
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        CHECK(peer_status(&iow.node[i]).links == 1);
    }
    return g;
}

static void not_committed(const struct iow_group *g, uint64_t warm_op)
{
    uint64_t digest;

    CHECK(!answered(NULL));
    CHECK(!iow_history_at(g->apps[0]->options.core.cluster, warm_op + 1,
                          &digest));
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        struct vsr_status s;

        vsr_io_replica_status(g->apps[i]->replica, &s, NULL);
        CHECK(s.committed == warm_op);
    }
}

static void finish_request(struct iow_group *g, uint64_t warm_op)
{
    /* Allow the slower uncapped schedule to finish before checking timing.
     * io_world compares the reply digest and checks the applied request's
     * identity and order in the history, not just the link or reply status. */
    CHECK(iow_run_until(answered, NULL, 4000 * IOW_MS));
    CHECK(reply_seen.op == warm_op + 1);
    CHECK(iow_run_until(all_applied, g, 1000 * IOW_MS));
    iow_check_answers(g);
}

static uint64_t established[REPLICAS];

static void same_carrier(struct iow_node *n)
{
    struct vsr_io_node_status s = peer_status(n);

    CHECK(s.state == VSR_IO_NODE_LINKED && s.links == 1);
    CHECK(s.linked_since_ns == established[n->index]);
}

static void surviving_carrier(void)
{
    struct iow_group g = warm(true);
    const uint64_t warm_op = reply_seen.op;
    const uint64_t cut = iow_now();
    const uint64_t deadline = RTO_BOUND_NS + COMMIT_ALLOWANCE_NS;
    struct vsr_io_stats before, during;
    uint64_t heal, took;

    for (uint32_t i = 0; i < REPLICAS; ++i) {
        established[i] = peer_status(&iow.node[i]).linked_since_ns;
    }
    iow.iterated = same_carrier;
    vsr_io_get_stats(g.apps[0]->node->io, &before);
    vsr_sim_partition(iow.sim, 0, 1, 1);
    submit(g.apps[0], 2);
    /* Heal just after the capped retry at about 3.4 s and after the
     * uncapped one at 3.0 s. The next waits end at about 4.4 and 6.2 s. */
    iow_run_for(SURVIVAL_CUT_NS);
    not_committed(&g, warm_op);
    vsr_io_get_stats(g.apps[0]->node->io, &during);
    CHECK(during.messages_sent > before.messages_sent);
    heal = iow_now();
    CHECK(heal - cut == SURVIVAL_CUT_NS);
    vsr_sim_partition(iow.sim, 0, 1, 0);
    finish_request(&g, warm_op);
    CHECK(reply_seen.at >= heal);
    took = reply_seen.at - heal;
    fprintf(stderr,
            "surviving carrier: cut %" PRIu64
            " ns, heal to commit reply %" PRIu64 " ns (deadline %" PRIu64
            " ns)\n",
            heal - cut, took, deadline);
    CHECK(took <= deadline);
    iow.iterated = NULL;
    iow_group_close(&g);
    iow_close();
}

static struct {
    uint64_t lost;
    uint64_t demand;
    uint64_t failed;
    uint64_t due;
    uint64_t redial;
    uint64_t linked;
} dial;

static void observe_dial(struct iow_node *n)
{
    struct vsr_io_node_status s;

    if (n != reply_seen.primary->node) {
        return;
    }
    s = peer_status(n);
    if (s.state == VSR_IO_NODE_UNLINKED && s.last_error == -ECONNRESET &&
        dial.lost == 0) {
        CHECK(s.next_dial_ns == VSR_NO_DEADLINE);
        dial.lost = iow_now();
    } else if (s.state == VSR_IO_NODE_PENDING && dial.demand == 0) {
        CHECK(dial.lost != 0);
        dial.demand = iow_now();
    } else if (s.state == VSR_IO_NODE_UNLINKED && s.last_error == -ETIMEDOUT &&
               dial.failed == 0) {
        CHECK(dial.demand != 0);
        dial.failed = iow_now();
        dial.due = s.next_dial_ns;
    } else if (s.state == VSR_IO_NODE_PENDING && dial.failed != 0 &&
               dial.redial == 0) {
        dial.redial = iow_now();
    } else if (s.state == VSR_IO_NODE_LINKED && dial.redial != 0 &&
               dial.linked == 0) {
        /* Observe the completed handshake at the fixture clock; the
         * engine's linked_since_ns can still name its previous poll. */
        CHECK(pair_linked(NULL));
        dial.linked = iow_now();
    }
}

static bool backed_off(void *ctx)
{
    (void)ctx;
    return dial.failed != 0;
}

static void expired_carrier(void)
{
    struct iow_group g = warm(false);
    const uint64_t warm_op = reply_seen.op;
    const uint64_t cut = iow_now();
    const uint64_t bound =
        DIAL_TIMEOUT_NS + (BACKOFF_NS << 4) + HANDSHAKE_ALLOWANCE_NS;
    uint64_t heal;

    /* Use the simulator's reset policy at the representative 14.4 s
     * threshold; it does not simulate Linux's retry exhaustion. The cut
     * continues after reset so the next demand first meets a hung CONNECT. */
    iow.iterated = observe_dial;
    vsr_sim_partition(iow.sim, 0, 1, 1);
    submit(g.apps[0], 2);
    CHECK(iow_run_until(backed_off, NULL, RESET_AFTER_NS + 1000 * IOW_MS));
    CHECK(dial.lost - cut >= RESET_AFTER_NS);
    CHECK(dial.demand > dial.lost);
    CHECK(dial.failed - dial.demand == DIAL_TIMEOUT_NS);
    CHECK(dial.due - dial.failed == BACKOFF_NS);
    iow_run_for(PATH_NS);
    not_committed(&g, warm_op);
    heal = iow_now();
    CHECK(heal < dial.due);
    vsr_sim_partition(iow.sim, 0, 1, 0);
    CHECK(iow_run_until(pair_linked, NULL, bound));
    CHECK(dial.redial == dial.due);
    CHECK(dial.linked > dial.redial &&
          dial.linked - dial.redial <= HANDSHAKE_ALLOWANCE_NS);
    CHECK(dial.linked - heal <= bound);
    not_committed(&g, warm_op);
    iow.iterated = NULL;
    finish_request(&g, warm_op);
    CHECK(reply_seen.at > dial.linked);
    fprintf(stderr,
            "expired carrier: cut %" PRIu64 " ns (reset after %" PRIu64
            " ns), reset to demand %" PRIu64 " ns, failed dial %" PRIu64
            " ns, backoff %" PRIu64 " ns, successful dial and HELLOs %" PRIu64
            " ns; heal to relink %" PRIu64 " ns (bound %" PRIu64
            " ns), heal to commit reply %" PRIu64 " ns\n",
            heal - cut, dial.lost - cut, dial.demand - dial.lost,
            dial.failed - dial.demand, dial.redial - dial.failed,
            dial.linked - dial.redial, dial.linked - heal, bound,
            reply_seen.at - heal);
    iow_group_close(&g);
    iow_close();
}

int main(void)
{
    surviving_carrier();
    expired_carrier();
    return 0;
}
