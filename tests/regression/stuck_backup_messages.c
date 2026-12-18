#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"
#include "protocol.h"

#include <stdint.h>
#include <stdio.h>

/* A replica whose disk is stuck keeps taking messages.
 *
 * docs/design/decisions/messages-dropped-not-refused.md: a PREPARE a backup
 * can't keep, a fetch it can't serve now and a READ_PROBE it can't
 * acknowledge are consumed and dropped, never refused with VSR_AGAIN, so the
 * host's message queue never waits behind them. The sender repeats each on its
 * own timer.
 *
 * Origin: goal 441 (documents/stuck-disk.md section 1 item 2). A backup whose
 * STOREs hung filled its log cache with entries it couldn't store and refused
 * the next PREPARE; the io host's queue sat behind it, the primary's COMMITs
 * with it, and the backup's election timer expired.
 *
 * Three members over the in-memory host, in both durability modes. An effect
 * is held by not executing or completing it. Every message the test delivers
 * must be consumed: delivery CHECKs it. */

enum { COUNT = 3, VIEW_TIMEOUT = 50, RETRY = 5, LEARNER = 9 };

static const struct vsr_member members[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership seed = {0, members, COUNT, 1};

struct host {
    struct mem_cluster *cluster;
    struct mem_node *nodes[COUNT];
    uint64_t now;
    struct mem_node *primary, *stuck, *other;
    bool hold_stores;   /* The stuck replica's STOREs. */
    bool hold_sends;    /* The stuck replica's SENDs. */
    bool hold_loads;    /* The primary's LOADs of entries. */
    bool hold_to_stuck; /* Messages to the stuck replica stay queued. */
    uint64_t cut_off;   /* Messages to this replica are lost; 0 none. */
    uint64_t no_probes; /* READ_PROBEs to this replica are lost; 0 none. */
    uint64_t request;   /* The client's last request number. */
    size_t fetches[COUNT + 1];   /* GET_STATE and GET_LOG sent, by replica. */
    size_t chunks[COUNT + 1];    /* Fetch replies delivered, by replica. */
    size_t calls;                /* View-change messages sent. */
    size_t probes;               /* READ_PROBEs delivered to the stuck one. */
    struct vsr_revision offered; /* By the last fetch reply to LEARNER, */
    uint64_t offered_end;        /* with its log's end. */
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static const struct vsr_protocol *protocol(struct mem_node *node)
{
    return vsr_protocol_const(mem_node_core(node));
}

/* What the node's store holds, apart from what the core has in memory. */
static uint64_t stored_end(struct mem_node *node)
{
    struct mem_store *store = mem_node_store(node);
    const struct vsr_recovered *recovered =
        mem_store_recovered(store, mem_store_readable(store));
    CHECK(recovered != NULL);
    return recovered->log_end;
}

static bool held(const struct host *h, struct mem_node *node,
                 const struct vsr_op *op)
{
    if (node == h->stuck && h->hold_stores && op->type == VSR_OP_STORE)
        return true;
    if (node == h->stuck && h->hold_sends && op->type == VSR_OP_SEND)
        return true;
    return node == h->primary && h->hold_loads && op->type == VSR_OP_LOAD &&
           ((const struct vsr_store_read *)op->data)->type == VSR_LOAD_LOG;
}

static void drain(struct mem_node *node)
{
    for (int turn = 0; turn < 1000; turn++) {
        const struct mem_step step = mem_node_event(node, NULL);
        CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
        if ((step.flags & VSR_UPDATE_MORE) == 0)
            return;
    }
    CHECK(false);
}

/* Deliver a message to an idle node; it must be consumed, not refused. */
static struct mem_step receive(struct mem_node *node,
                               const struct vsr_message *message)
{
    drain(node);
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, message, 1};
    const struct mem_step step = mem_node_event(node, &event);
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    CHECK(step.consumed == 1);
    CHECK((step.flags & VSR_UPDATE_INPUT_BLOCKED) == 0);
    return step;
}

static void count(struct host *h, const struct vsr_message *m, uint64_t to)
{
    if (m->type == VSR_MSG_GET_STATE || m->type == VSR_MSG_GET_LOG)
        h->fetches[m->from <= COUNT ? m->from : 0]++;
    if ((m->type == VSR_MSG_NEW_STATE || m->type == VSR_MSG_LOG ||
         m->type == VSR_MSG_STATE_UNAVAILABLE) &&
        to <= COUNT)
        h->chunks[to]++;
    if (m->type == VSR_MSG_NEW_STATE && to == LEARNER) {
        const struct vsr_state_chunk *chunk = m->body;
        h->offered = chunk->state.revision;
        h->offered_end = chunk->state.log_end;
    }
    if (m->type == VSR_MSG_START_VIEW_CHANGE ||
        m->type == VSR_MSG_DO_VIEW_CHANGE || m->type == VSR_MSG_START_VIEW)
        h->calls++;
    if (m->type == VSR_MSG_READ_PROBE && to == mem_node_id(h->stuck))
        h->probes++;
}

/* Delivers the first message that may go; false if none. */
static bool deliver_one(struct host *h)
{
    for (size_t i = 0; i < mem_cluster_messages(h->cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(h->cluster, i, &to);
        if (h->hold_to_stuck && to == mem_node_id(h->stuck))
            continue;
        struct mem_node *destination = mem_cluster_find(h->cluster, to);
        count(h, m, to);
        if (destination == NULL || to == h->cut_off ||
            (m->type == VSR_MSG_READ_PROBE && to == h->no_probes)) {
            mem_cluster_drop(h->cluster, i);
            return true;
        }
        receive(destination, m);
        mem_cluster_drop(h->cluster, i);
        return true;
    }
    return false;
}

static void pump(struct host *h)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < COUNT; i++) {
            struct mem_node *node = h->nodes[i];
            const struct mem_step step = mem_node_event(node, NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            progress |=
                step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
            for (size_t j = 0; j < mem_node_effects(node); j++) {
                if (held(h, node, mem_node_effect(node, j)))
                    continue;
                if (mem_node_complete(node, j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        progress |= deliver_one(h);
        mem_cluster_check(h->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(struct host *h, uint64_t delta)
{
    h->now += delta;
    for (uint32_t i = 0; i < COUNT; i++) {
        drain(h->nodes[i]);
        CHECK(mem_node_time(h->nodes[i], h->now).consumed == 1);
    }
    pump(h);
}

/* One request from the client; it is answered once committed. */
static void request(struct host *h)
{
    const uint64_t committed = status(h->primary).committed;
    const struct vsr_blob body = {0};
    const struct vsr_request request = {
        {{10, 20}, ++h->request}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, h->request, &request,
                                    1};
    drain(h->primary);
    CHECK(mem_node_event(h->primary, &event).consumed == 1);
    pump(h);
    CHECK(status(h->primary).committed > committed);
}

static struct host create(uint32_t durability, uint32_t transfers)
{
    struct host h = {.cluster = mem_cluster_create()};
    for (uint32_t i = 0; i < COUNT; i++) {
        struct vsr_options options = mem_options(members[i].id, &seed);
        options.durability = durability;
        options.limits.transfers = transfers;
        CHECK(options.view_timeout_ns == VIEW_TIMEOUT);
        CHECK(options.retry_ns == RETRY);
        h.nodes[i] = mem_cluster_add(h.cluster, &options);
    }
    tick(&h, 0);
    for (uint32_t i = 0; i < COUNT; i++)
        CHECK(status(h.nodes[i]).state == VSR_STATE_NORMAL);
    const uint64_t primary = status(h.nodes[0]).primary;
    for (uint32_t i = 0; i < COUNT; i++) {
        if (mem_node_id(h.nodes[i]) == primary)
            h.primary = h.nodes[i];
        else if (h.stuck == NULL)
            h.stuck = h.nodes[i];
        else
            h.other = h.nodes[i];
    }
    CHECK(h.primary != NULL && h.other != NULL);
    request(&h);
    return h;
}

static void check_still(struct host *h)
{
    for (uint32_t i = 0; i < COUNT; i++) {
        const struct vsr_status s = status(h->nodes[i]);
        CHECK(s.state == VSR_STATE_NORMAL && s.view == 0);
        CHECK(s.primary == mem_node_id(h->primary));
    }
    CHECK(h->calls == 0);
}

/* The queued PREPARE to the stuck replica whose batch begins at op. */
static size_t prepare_of(struct host *h, uint64_t op)
{
    for (size_t i = 0; i < mem_cluster_messages(h->cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(h->cluster, i, &to);
        if (m->type == VSR_MSG_PREPARE && to == mem_node_id(h->stuck) &&
            ((const struct vsr_prepare *)m->body)->batch.entries[0].op == op)
            return i;
    }
    CHECK(false);
    return SIZE_MAX;
}

/* Acceptance 1 and 2: a backup whose STOREs are held, its log cache full of
 * entries it hasn't stored, consumes each further PREPARE, takes none of its
 * new entries, and stays NORMAL in its view; the primary's COMMITs renew its
 * election timer. Once the STOREs complete it takes the entries sent again. */
static void stuck_backup(uint32_t durability)
{
    struct host h = create(durability, 8);
    const uint64_t cache = mem_options(1, &seed).limits.log_cache_entries;
    h.hold_stores = true;
    while (protocol(h.stuck)->log_end - stored_end(h.stuck) < cache) {
        CHECK(h.request < 4 * cache);
        request(&h);
    }

    /* The PREPAREs of the two entries after a full cache: the first is cut,
     * the next lies past the cut. Each, and a COMMIT past the backup's log
     * right after, is consumed and renews the backup's election timer. */
    h.hold_to_stuck = true;
    request(&h);
    request(&h);
    const uint64_t end = protocol(h.stuck)->log_end;
    for (uint64_t op = end; op <= end + 1; op++) {
        const uint64_t election = protocol(h.stuck)->election_at;
        tick(&h, 1);
        const size_t index = prepare_of(&h, op);
        const struct mem_step step =
            receive(h.stuck, mem_cluster_message(h.cluster, index, NULL));
        CHECK(step.result == VSR_OK);
        mem_cluster_drop(h.cluster, index);
        CHECK(protocol(h.stuck)->log_end == end);
        CHECK(vsr_protocol_cut(mem_node_core(h.stuck)));
        CHECK(protocol(h.stuck)->election_at > election);
    }
    const uint64_t election = protocol(h.stuck)->election_at;
    tick(&h, 1);
    const struct vsr_status primary = status(h.primary);
    CHECK(primary.committed > end);
    const struct vsr_message commit = {{1, 1},
                                       primary.epoch,
                                       primary.view,
                                       mem_node_id(h.primary),
                                       VSR_MSG_COMMIT,
                                       0,
                                       primary.committed,
                                       NULL};
    CHECK(receive(h.stuck, &commit).result == VSR_OK);
    CHECK(protocol(h.stuck)->election_at > election);
    CHECK(protocol(h.stuck)->log_end == end);
    h.hold_to_stuck = false;
    pump(&h);
    check_still(&h);

    /* Five view timeouts of heartbeats and requests. */
    const size_t fetches = h.fetches[mem_node_id(h.stuck)];
    for (uint64_t elapsed = 0; elapsed < 5 * VIEW_TIMEOUT; elapsed += RETRY) {
        tick(&h, RETRY);
        if (elapsed % (2 * RETRY) == 0)
            request(&h);
        check_still(&h);
        CHECK(h.fetches[mem_node_id(h.stuck)] == fetches);
        CHECK(protocol(h.stuck)->log_end - stored_end(h.stuck) <= cache);
    }
    CHECK(status(h.other).committed == status(h.primary).committed);
    CHECK(status(h.stuck).committed < status(h.primary).committed);

    /* The STOREs complete: the backup takes what is sent again. */
    h.hold_stores = false;
    pump(&h);
    const uint32_t self = protocol(h.stuck)->self;
    for (int round = 0; round < 20; round++) {
        if (protocol(h.primary)->peers[self].prepared + 1 ==
                protocol(h.primary)->stable_end &&
            status(h.stuck).committed == status(h.primary).committed)
            break;
        tick(&h, RETRY);
    }
    CHECK(protocol(h.primary)->peers[self].prepared + 1 ==
          protocol(h.primary)->stable_end);
    CHECK(protocol(h.stuck)->stable_end == protocol(h.primary)->stable_end);
    CHECK(status(h.stuck).committed == status(h.primary).committed);
    CHECK(h.fetches[mem_node_id(h.stuck)] == fetches);
    check_still(&h);
    mem_cluster_destroy(h.cluster);
}

/* Acceptance 3: a fetch to a replica whose only server slot is busy is
 * consumed with no reply; the fetching replica asks again after retry_ns and
 * is served once the slot is free. The slot is taken by a learner's range
 * fetch whose LOAD is held. */
static void busy_server(uint32_t durability)
{
    struct host h = create(durability, 1);
    struct vsr_fetch fetch = {{{LEARNER, 1}, 1}, {{0, 0}, 0}, 0, 0, 2048, 1, 0};
    const struct vsr_status primary = status(h.primary);
    struct vsr_message message = {
        {1, 1}, primary.epoch, primary.view, LEARNER, VSR_MSG_GET_STATE, 0,
        0,      &fetch};
    receive(h.primary, &message);
    pump(&h);
    CHECK(h.offered_end > 1);
    fetch.revision = h.offered;
    fetch.first = 1;
    fetch.end = h.offered_end;
    fetch.nonce.counter = 2;
    h.hold_loads = true;
    receive(h.primary, &message);
    pump(&h);
    bool loading = false;
    for (size_t i = 0; i < mem_node_effects(h.primary); i++)
        loading |= mem_node_effect(h.primary, i)->type == VSR_OP_LOAD;
    CHECK(loading);

    /* The other backup falls behind, then learns of it from a COMMIT. */
    h.cut_off = mem_node_id(h.other);
    request(&h);
    request(&h);
    h.cut_off = 0;
    const uint64_t lagging = mem_node_id(h.other);
    const struct vsr_status now = status(h.primary);
    const struct vsr_message commit = {
        {1, 1},         now.epoch, now.view,      mem_node_id(h.primary),
        VSR_MSG_COMMIT, 0,         now.committed, NULL};
    receive(h.other, &commit);
    pump(&h);
    CHECK(h.fetches[lagging] == 1);
    for (int round = 0; round < 4; round++)
        tick(&h, RETRY);
    CHECK(h.fetches[lagging] >= 2);
    CHECK(h.chunks[lagging] == 0);
    CHECK(status(h.other).committed < status(h.primary).committed);

    /* The slot frees; the next ask is served. */
    h.hold_loads = false;
    pump(&h);
    for (int round = 0; round < 10; round++) {
        if (status(h.other).state == VSR_STATE_NORMAL &&
            status(h.other).committed == status(h.primary).committed)
            break;
        tick(&h, RETRY);
    }
    CHECK(h.chunks[lagging] >= 1);
    CHECK(status(h.other).state == VSR_STATE_NORMAL);
    CHECK(status(h.other).committed == status(h.primary).committed);
    mem_cluster_destroy(h.cluster);
}

static size_t acks(struct mem_node *node)
{
    size_t result = 0;
    for (size_t i = 0; i < mem_node_effects(node); i++) {
        const struct vsr_op *op = mem_node_effect(node, i);
        if (op->type == VSR_OP_SEND &&
            ((const struct vsr_message *)op->data)->type == VSR_MSG_READ_ACK)
            result++;
    }
    return result;
}

/* Acceptance 4: a backup whose operation slots are all held SENDs can't emit
 * a READ_ACK. The primary's probe is consumed and dropped; its next probe of
 * the round, once the SENDs complete, gets the acknowledgement. The other
 * backup never sees a probe, so only this one can confirm the round. */
static void probe_without_ack(uint32_t durability)
{
    struct host h = create(durability, 8);
    const struct vsr_status primary = status(h.primary);
    h.hold_sends = true;
    h.no_probes = mem_node_id(h.other);
    /* Probes of other rounds take the backup's operation slots. */
    struct vsr_nonce nonce = {{mem_node_id(h.primary), 7}, 0};
    const struct vsr_message probe = {{1, 1},
                                      primary.epoch,
                                      primary.view,
                                      mem_node_id(h.primary),
                                      VSR_MSG_READ_PROBE,
                                      0,
                                      primary.committed,
                                      &nonce};
    bool full = false;
    for (int i = 0; i < 1000 && !full; i++) {
        const size_t before = acks(h.stuck);
        nonce.counter++;
        CHECK(receive(h.stuck, &probe).result == VSR_OK);
        drain(h.stuck);
        full = acks(h.stuck) == before;
    }
    CHECK(full);
    const size_t emitted = acks(h.stuck);

    const struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE,
                                             VSR_READ_LINEARIZABLE, 0};
    const struct vsr_event read = {VSR_EVENT_READ, 0, 101, &barrier, 1};
    drain(h.primary);
    CHECK(mem_node_event(h.primary, &read).consumed == 1);
    const size_t probes = h.probes;
    pump(&h);
    CHECK(h.probes == probes + 1);
    CHECK(acks(h.stuck) == emitted);
    CHECK(mem_node_reads(h.primary) == 0);

    /* The SENDs complete; acknowledgements of other rounds don't count. */
    h.hold_sends = false;
    pump(&h);
    CHECK(mem_node_reads(h.primary) == 0);
    tick(&h, RETRY);
    CHECK(h.probes == probes + 2);
    CHECK(mem_node_reads(h.primary) == 1);
    CHECK(mem_node_read(h.primary, 0)->cookie == 101);
    check_still(&h);
    mem_cluster_destroy(h.cluster);
}

int main(void)
{
    static const uint32_t modes[] = {VSR_DURABLE, VSR_REPLICATED};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        fprintf(stderr, "stuck_backup_messages: %s\n",
                modes[i] == VSR_DURABLE ? "durable" : "replicated");
        stuck_backup(modes[i]);
        busy_server(modes[i]);
        probe_without_ack(modes[i]);
    }
    return 0;
}
