#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

/* Regression for a primary whose appending STORE carried more than
 * message_bytes of commands, found by tests/fuzzy/iocluster: replay
 * `./tests/fuzzy/iocluster 4 1 200 trace 0` from a build directory, before
 * the fix (4 members, VSR_DURABLE, batch_entries 13, command_bytes 64,
 * message_bytes 128, five clients asking at once).
 *
 * store_poll packed up to batch_entries entries from written_end whatever
 * their command bytes. Every other batch of entries stops at message_bytes of
 * payload (docs/design/core/log.md), and the I/O layer's store sizes its
 * records for that (docs/design/io/store-format.md "The record limit"): it
 * refused the record with VSR_IO_FAILED and fenced, and the primary failed
 * with VSR_FAILURE_STORAGE. The memory store refuses nothing, so the test
 * checks every STORE's APPEND payload itself.
 *
 * Three members with those limits. Twelve clients each send the primary a
 * command of command_bytes at one time, 768 bytes in all, one short of a
 * batch of batch_entries, so its batch delay would hold the STORE for more.
 * Every STORE any member issues carries at most message_bytes of APPEND
 * payload; the primary appends each command once, in order, and the entries
 * a STORE leaves go in the next; once the pending commands no longer fit in
 * message_bytes the STORE goes out before the delay ends; every member
 * applies every command, and each is answered OK once. */

enum {
    MEMBERS = 3,
    BATCH = 13,
    CLIENTS = 12,
    COMMAND = 64,
    MESSAGE = 128,
    DELAY = 4,
    ROUNDS = 64
};

static const struct vsr_member members[MEMBERS] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership membership = {0, members, MEMBERS, 1};
static unsigned char bytes[COMMAND];
static const struct vsr_span span = {bytes, COMMAND};
static const struct vsr_blob body = {&span, COMMAND, 1, 0};

struct group {
    struct mem_cluster *cluster;
    struct mem_node *nodes[MEMBERS];
    uint64_t now;
    uint64_t seen[MEMBERS]; /* the last STORE sequence checked, per member */
    uint32_t appended[CLIENTS]; /* times the primary appended each command */
    uint64_t next_op; /* the op the primary's next appended command takes */
    uint32_t early;   /* APPEND STOREs the primary issued before the delay */
    uint32_t stores;  /* APPEND STOREs the primary issued for the commands */
    struct mem_node *primary;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;

    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

/* Checks an APPEND's payload against message_bytes and, at the primary, the
 * commands it carries against those sent. */
static void check_append(struct group *group, bool primary,
                         const struct vsr_change *change)
{
    const struct vsr_entry *entries = change->data;
    uint64_t payload = 0;
    bool commands = false;

    for (uint32_t i = 0; i < change->count; i++) {
        const struct vsr_entry *entry = &entries[i];

        CHECK(entry->op == change->first + i);
        if (entry->type != VSR_REQUEST_COMMAND)
            continue;
        payload += ((const struct vsr_blob *)entry->body)->size;
        if (!primary)
            continue;
        const uint64_t client = entry->request.client.hi - 1000;
        CHECK(client < CLIENTS);
        CHECK(group->next_op == 0 || entry->op == group->next_op);
        group->next_op = entry->op + 1;
        group->appended[client]++;
        commands = true;
    }
    if (payload > MESSAGE)
        fprintf(stderr,
                "STORE of [%" PRIu64 ", %" PRIu64 ") carries %" PRIu64
                " bytes of commands\n",
                change->first, change->first + change->count, payload);
    CHECK(payload <= MESSAGE);
    if (commands) {
        group->stores++;
        if (group->now == 0)
            group->early++;
    }
}

/* Checks every STORE member i has issued since the last call. */
static void check_stores(struct group *group, size_t i)
{
    struct mem_node *node = group->nodes[i];
    uint64_t last = group->seen[i];

    for (size_t j = 0; j < mem_node_effects(node); j++) {
        const struct vsr_op *op = mem_node_effect(node, j);
        const struct vsr_store *store = op->data;

        if (op->type != VSR_OP_STORE || store->sequence <= group->seen[i])
            continue;
        if (store->sequence > last)
            last = store->sequence;
        for (uint32_t k = 0; k < store->count; k++)
            if (store->changes[k].type == VSR_STORE_APPEND)
                check_append(group, node == group->primary, &store->changes[k]);
    }
    group->seen[i] = last;
}

/* Steps every member, checks the STOREs it issued, completes one of its
 * effects OK and delivers one message, until nothing moves. */
static void drive(struct group *group)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;

        for (size_t i = 0; i < MEMBERS; i++) {
            struct mem_node *node = group->nodes[i];
            const struct mem_step step = mem_node_event(node, NULL);

            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            check_stores(group, i);
            for (size_t j = 0; j < mem_node_effects(node); j++) {
                if (mem_node_complete(node, j, VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
            (void)status(node);
        }
        for (size_t i = 0; i < mem_cluster_messages(group->cluster); i++) {
            if (mem_cluster_deliver(group->cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(group->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Advances time by one and lets the group act on it. */
static void pass(struct group *group)
{
    group->now += 1;
    for (size_t i = 0; i < MEMBERS; i++) {
        for (unsigned attempt = 0;; attempt++) {
            CHECK(attempt < 10000);
            const struct mem_step step =
                mem_node_time(group->nodes[i], group->now);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.consumed == 1)
                break;
        }
    }
    drive(group);
}

static struct mem_node *leader(struct group *group)
{
    for (size_t i = 0; i < MEMBERS; i++) {
        const struct vsr_status s = status(group->nodes[i]);

        if (s.state == VSR_STATE_NORMAL &&
            s.primary == mem_node_id(group->nodes[i]))
            return group->nodes[i];
    }
    return NULL;
}

/* OK replies the primary gave route. */
static uint32_t answers(struct mem_node *node, uint64_t route)
{
    uint32_t count = 0;

    for (size_t i = 0; i < mem_node_replies(node); i++) {
        uint64_t found;
        const struct vsr_reply *reply = mem_node_reply(node, i, &found);

        if (found == route) {
            CHECK(reply->status == VSR_REPLY_OK);
            count++;
        }
    }
    return count;
}

static bool answered(struct group *group)
{
    for (uint64_t c = 0; c < CLIENTS; c++)
        if (answers(group->primary, c + 1) == 0)
            return false;
    return true;
}

int main(int argc, char **argv)
{
    struct group group = {.cluster = mem_cluster_create()};

    (void)argv;
    CHECK(argc == 1);
    for (size_t i = 0; i < COMMAND; i++)
        bytes[i] = (unsigned char)i;
    CHECK(CLIENTS < BATCH && CLIENTS * COMMAND > MESSAGE);
    for (uint32_t i = 0; i < MEMBERS; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);

        options.limits.batch_entries = BATCH;
        options.limits.command_bytes = COMMAND;
        options.limits.message_bytes = MESSAGE;
        options.batch_delay_ns = DELAY;
        CHECK(options.limits.log_cache_entries >= BATCH);
        CHECK(options.limits.pending_requests >= CLIENTS);
        CHECK(options.limits.client_cache_entries >= CLIENTS);
        CHECK(options.durability == VSR_DURABLE);
        group.nodes[i] = mem_cluster_add(group.cluster, &options);
        CHECK(group.nodes[i] != NULL);
    }
    /* The group settles at time 0; the commands come before time passes. */
    for (size_t i = 0; i < MEMBERS; i++)
        CHECK(mem_node_time(group.nodes[i], 0).consumed == 1);
    drive(&group);
    group.primary = leader(&group);
    CHECK(group.primary != NULL);
    for (uint64_t c = 0; c < CLIENTS; c++) {
        const struct vsr_request request = {
            {{1000 + c, 1}, 1}, 0, VSR_REQUEST_COMMAND, 0, &body};
        const struct vsr_event event = {VSR_EVENT_REQUEST, 0, c + 1, &request,
                                        1};
        const struct mem_step step = mem_node_event(group.primary, &event);

        CHECK(step.result == VSR_OK && step.consumed == 1);
    }
    drive(&group);
    for (unsigned round = 0; round < ROUNDS && !answered(&group); round++)
        pass(&group);
    CHECK(answered(&group));
    CHECK(leader(&group) == group.primary);
    const uint64_t last = group.next_op - 1;
    for (uint64_t c = 0; c < CLIENTS; c++) {
        CHECK(group.appended[c] == 1);
        CHECK(answers(group.primary, c + 1) == 1);
    }
    CHECK(status(group.primary).committed >= last);
    for (size_t i = 0; i < MEMBERS; i++)
        CHECK(mem_node_applied(group.nodes[i]) >= last);
    CHECK(group.stores > 1 && group.early > 0);
    printf("%u STOREs appended %u commands, %u before the batch delay\n",
           group.stores, (unsigned)CLIENTS, group.early);
    mem_cluster_destroy(group.cluster);
    return 0;
}
