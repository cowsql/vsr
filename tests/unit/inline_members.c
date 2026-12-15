#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"
#include "objects.h"

#include <string.h>

/* The core's per-member arrays are inline and sized by VSR_MAX_MEMBERS:
 * protocol (current, previous, peers), epochs (pending memberships, started),
 * reads (acknowledged, sent), checkpoint (coverage) and transition (round
 * peers, offers that embed an epoch and a checkpoint). A cluster of
 * VSR_MAX_MEMBERS replicas in both epochs uses every index of every array, and
 * a manifest of VSR_MAX_SPANS spans fills an offer's checkpoint record. The
 * harness checks each offer against the stored revision it names; this test
 * checks the offer a learner receives against the configuration and the
 * checkpoint the node publishes, and that the offer holds copies. */

enum { PEER = 100, NODES = VSR_MAX_MEMBERS };

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static void run(struct mem_cluster *cluster)
{
    CHECK(mem_cluster_run(cluster, 1000000) < 1000000);
    mem_cluster_check(cluster);
}

static void submit(struct mem_node *node, struct vsr_request request,
                   uint64_t route)
{
    const struct vsr_event event = {VSR_EVENT_REQUEST, VSR_IO_OK, route,
                                    &request, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

static void read(struct mem_node *node, uint64_t cookie)
{
    const struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE,
                                             VSR_READ_LINEARIZABLE, 0};
    const struct vsr_event event = {VSR_EVENT_READ, 0, cookie, &barrier, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

static void expect_configuration(struct mem_node *node, uint64_t epoch,
                                 const struct vsr_membership *current,
                                 const struct vsr_membership *previous)
{
    const struct vsr_status s = status(node);
    CHECK(s.epoch == epoch && s.state == VSR_STATE_NORMAL);
    CHECK(vsr_membership_equal(s.configuration->current, current));
    CHECK(s.configuration->current->count == NODES);
    CHECK((s.configuration->previous == NULL) == (previous == NULL));
    if (previous != NULL)
        CHECK(vsr_membership_equal(s.configuration->previous, previous));
}

/* The NEW_STATE answer to a GET_STATE from the learner PEER: a discovery
 * for a zero revision, else the range [end, end) of the named revision. */
static const struct vsr_state_chunk *get_state(struct mem_cluster *cluster,
                                               struct mem_node *node,
                                               struct vsr_revision revision,
                                               uint64_t end)
{
    static uint64_t nonce;
    const struct vsr_fetch request = {
        {{PEER, 1}, ++nonce}, revision, end, end, 1024 + 64, 1, 0};
    const struct vsr_message message = {{1, 1},
                                        status(node).epoch,
                                        status(node).view,
                                        PEER,
                                        VSR_MSG_GET_STATE,
                                        0,
                                        0,
                                        &request};
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &message, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
    for (size_t turn = 0; turn < 1000; turn++) {
        (void)mem_node_event(node, NULL);
        for (size_t i = 0; i < mem_node_effects(node); i++)
            (void)mem_node_complete(node, i, VSR_IO_OK);
        for (size_t i = 0; i < mem_cluster_messages(cluster); i++) {
            uint64_t to;
            const struct vsr_message *answer =
                mem_cluster_message(cluster, i, &to);
            if (to != PEER)
                continue;
            CHECK(answer->type == VSR_MSG_NEW_STATE);
            const struct vsr_state_chunk *chunk = answer->body;
            CHECK(chunk->nonce.counter == nonce);
            return chunk;
        }
    }
    CHECK(false);
    return NULL;
}

static void drop_answers(struct mem_cluster *cluster)
{
    for (size_t i = mem_cluster_messages(cluster); i > 0; i--) {
        uint64_t to;
        (void)mem_cluster_message(cluster, i - 1, &to);
        if (to == PEER)
            mem_cluster_drop(cluster, i - 1);
    }
}

static void reconfigure(struct mem_cluster *cluster, struct mem_node *primary,
                        const struct vsr_membership *next, uint64_t client)
{
    submit(primary,
           (struct vsr_request){
               {{60, client}, 1}, client - 1, VSR_REQUEST_RECONFIGURE, 0, next},
           10 + client);
    run(cluster);
}

/* A START_EPOCH whose boundary the replica has not committed waits for its
 * fence in the core's own copy of the descriptor. The copy holds every member
 * of both memberships: the sender's arrays and descriptor are overwritten
 * before the fence completes, and the harness's clone of the message, which
 * this test cannot reach, is released by the core when it consumes it. */
static void waiting_descriptor(void)
{
    struct vsr_member old[NODES], sent[NODES], previous[NODES];
    for (uint32_t i = 0; i < NODES; i++)
        old[i] = sent[i] = previous[i] =
            (struct vsr_member){i + 1, VSR_MEMBER_FULL, 0};
    sent[NODES - 1].role = VSR_MEMBER_WITNESS;
    const uint32_t faults = (NODES - 1) / 2;
    const struct vsr_membership seed = {0, old, NODES, faults};

    struct mem_cluster *cluster = mem_cluster_create();
    struct vsr_options options = mem_options(1, &seed);
    struct mem_node *node = mem_cluster_add(cluster, &options);
    CHECK(mem_node_time(node, 0).consumed == 1);
    run(cluster);
    CHECK(status(node).epoch == 0 && status(node).committed == 0);

    /* Copies of what is sent, made before the originals are overwritten. */
    struct vsr_member expected_current[NODES], expected_previous[NODES];
    memcpy(expected_current, sent, sizeof(sent));
    memcpy(expected_previous, previous, sizeof(previous));
    const struct vsr_membership want_current = {1, expected_current, NODES,
                                                faults};
    const struct vsr_membership want_previous = {0, expected_previous, NODES,
                                                 faults};

    struct vsr_membership current = {1, sent, NODES, faults};
    struct vsr_membership before = {0, previous, NODES, faults};
    struct vsr_epoch descriptor = {&current, &before, 1, VSR_EPOCH_STEADY, 0};
    const struct vsr_message message = {{1, 1},
                                        0,
                                        status(node).view,
                                        2,
                                        VSR_MSG_START_EPOCH,
                                        0,
                                        descriptor.boundary,
                                        &descriptor};
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &message, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
    CHECK(status(node).epoch == 0);

    /* Nothing the sender owns may be read from here on. */
    memset(sent, 0xa5, sizeof(sent));
    memset(previous, 0x5a, sizeof(previous));
    memset(&current, 0xa5, sizeof(current));
    memset(&before, 0x5a, sizeof(before));
    memset(&descriptor, 0xa5, sizeof(descriptor));

    run(cluster);
    const struct vsr_status s = status(node);
    CHECK(s.epoch == 1);
    CHECK(s.configuration->current->count == NODES);
    CHECK(s.configuration->previous != NULL &&
          s.configuration->previous->count == NODES);
    CHECK(s.configuration->current->members[NODES - 1].role ==
          VSR_MEMBER_WITNESS);
    CHECK(s.configuration->previous->members[NODES - 1].role ==
          VSR_MEMBER_FULL);
    CHECK(vsr_membership_equal(s.configuration->current, &want_current));
    CHECK(vsr_membership_equal(s.configuration->previous, &want_previous));
    mem_cluster_destroy(cluster);
}

int main(void)
{
    struct vsr_member old[NODES], one[NODES], two[NODES];
    for (uint32_t i = 0; i < NODES; i++)
        old[i] = one[i] = two[i] =
            (struct vsr_member){i + 1, VSR_MEMBER_FULL, 0};
    one[NODES - 1].role = two[NODES - 1].role = VSR_MEMBER_WITNESS;
    two[NODES - 2].role = VSR_MEMBER_WITNESS;
    const uint32_t faults = (NODES - 1) / 2;
    const struct vsr_membership group = {0, old, NODES, faults};
    const struct vsr_membership changed = {1, one, NODES, faults};
    const struct vsr_membership last = {2, two, NODES, faults};

    struct mem_cluster *cluster = mem_cluster_create();
    mem_cluster_set_manifest_spans(cluster, VSR_MAX_SPANS);
    struct mem_node *nodes[NODES];
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options(i + 1, &group);
        options.limits.log_cache_entries = 4;
        options.limits.batch_entries = 2;
        options.limits.client_cache_entries = 4;
        nodes[i] = mem_cluster_add(cluster, &options);
        CHECK(mem_node_time(nodes[i], 0).consumed == 1);
    }
    run(cluster);
    for (uint32_t i = 0; i < NODES; i++)
        expect_configuration(nodes[i], 0, &group, NULL);

    /* Every replica prepares: the primary's peer table reaches the last
     * index, and a linearizable read probes and counts every member. */
    const struct vsr_span span = {"inline", 6};
    const struct vsr_blob body = {&span, 6, 1, 0};
    for (uint64_t n = 1; n <= 3; n++) {
        submit(nodes[0],
               (struct vsr_request){
                   {{50, n}, 1}, 0, VSR_REQUEST_COMMAND, 0, &body},
               n);
        run(cluster);
    }
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(status(nodes[i]).committed == 3);
    read(nodes[0], 1);
    run(cluster);
    CHECK(mem_node_reads(nodes[0]) == 1);

    /* An offer at epoch 0, before any reconfiguration. */
    const struct vsr_revision none = {{0, 0}, 0};
    const struct vsr_state_chunk *chunk = get_state(cluster, nodes[0], none, 0);
    CHECK(vsr_epoch_equal(chunk->state.epoch, status(nodes[0]).configuration));
    CHECK(chunk->state.epoch->previous == NULL &&
          chunk->state.checkpoint == NULL);
    const struct vsr_revision before = chunk->state.revision;
    const uint64_t before_end = chunk->state.log_end;
    drop_answers(cluster);

    /* A reconfiguration keeps all NODES members, so the new epoch holds a
     * current and a previous membership of VSR_MAX_MEMBERS each. */
    reconfigure(cluster, nodes[0], &changed, 1);
    for (uint32_t i = 0; i < NODES; i++) {
        expect_configuration(nodes[i], 1, &changed, &group);
        CHECK(status(nodes[i]).configuration->phase == VSR_EPOCH_STEADY);
    }

    /* The checkpoint is advertised by every member and covers them all. */
    for (uint64_t n = 4; n <= 5; n++) {
        submit(nodes[0],
               (struct vsr_request){
                   {{50, n}, 1}, 1, VSR_REQUEST_COMMAND, 0, &body},
               n);
        run(cluster);
    }
    const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(nodes[0], &hint).consumed == 1);
    run(cluster);
    CHECK(status(nodes[0]).checkpoint_op != 0);

    /* The offer at epoch 1 names both memberships and a checkpoint with a
     * full manifest and its own epoch. */
    chunk = get_state(cluster, nodes[0], none, 0);
    const struct vsr_status s = status(nodes[0]);
    const struct vsr_log_state *offer = &chunk->state;
    CHECK(vsr_epoch_equal(offer->epoch, s.configuration));
    CHECK(offer->epoch->current->count == NODES);
    CHECK(offer->epoch->previous != NULL &&
          offer->epoch->previous->count == NODES);
    CHECK(offer->checkpoint != NULL);
    CHECK(offer->checkpoint->op == s.checkpoint_op);
    CHECK(offer->checkpoint->manifest.count == VSR_MAX_SPANS);
    CHECK(offer->checkpoint->manifest.size ==
          (uint64_t)VSR_MAX_SPANS * (VSR_MAX_SPANS + 1) / 2);
    for (uint32_t i = 0; i < VSR_MAX_SPANS; i++)
        CHECK(offer->checkpoint->manifest.spans[i].size == i + 1);
    CHECK(offer->checkpoint->epoch != NULL &&
          offer->checkpoint->epoch->current->count == NODES);
    CHECK(vsr_membership_equal(offer->checkpoint->epoch->current, &changed));
    const struct vsr_revision during = offer->revision;
    const uint64_t during_end = offer->log_end;
    const uint64_t checkpoint_op = offer->checkpoint->op;
    drop_answers(cluster);

    /* Another reconfiguration rewrites the node's own arrays. The retained
     * offers are copies: each still answers with the epoch it was cut at. */
    reconfigure(cluster, nodes[0], &last, 2);
    for (uint32_t i = 0; i < NODES; i++)
        expect_configuration(nodes[i], 2, &last, &changed);
    chunk = get_state(cluster, nodes[0], before, before_end);
    CHECK(chunk->state.revision.sequence == before.sequence);
    CHECK(vsr_membership_equal(chunk->state.epoch->current, &group));
    CHECK(chunk->state.epoch->previous == NULL);
    drop_answers(cluster);
    chunk = get_state(cluster, nodes[0], during, during_end);
    CHECK(chunk->state.revision.sequence == during.sequence);
    CHECK(vsr_membership_equal(chunk->state.epoch->current, &changed));
    CHECK(vsr_membership_equal(chunk->state.epoch->previous, &group));
    CHECK(chunk->state.checkpoint != NULL &&
          chunk->state.checkpoint->op == checkpoint_op);
    CHECK(vsr_membership_equal(chunk->state.checkpoint->epoch->current,
                               &changed));
    CHECK(chunk->state.checkpoint->manifest.count == VSR_MAX_SPANS);
    drop_answers(cluster);
    mem_cluster_destroy(cluster);
    waiting_descriptor();
    return 0;
}
