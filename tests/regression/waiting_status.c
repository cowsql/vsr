#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"
#include "protocol.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A replica's waits and warnings: vsr_status.waiting (include/vsr.h enum
 * vsr_waiting; docs/vsr-api.md "Application operations and failures").
 *
 * A flag is set once its cause has lasted view_timeout_ns, at the first TIME at
 * or past its onset, and cleared as soon as the cause is gone. While the onset
 * is ahead and the cause holds, the step's deadline is at most the onset, and
 * the step that sets or clears a flag reports VSR_UPDATE_STATE_CHANGED.
 *
 * The in-memory host runs both durability modes. The disk and quorum scripts
 * advance only replica 1's clock after boot, so no member elects; the recovery
 * scripts also advance the other clocks. The host holds an effect by not
 * executing or completing it, and fails one by completing it with an error.
 * Every step the test makes,
 * but the completions that carry data, is checked: a change of waiting comes
 * with STATE_CHANGED, vsr_protocol_aside says whether STORE, LOAD or ROOM is
 * set, QUORUM is only a NORMAL primary's, and a replica that does no protocol
 * work waits for nothing.
 *
 * - store: the primary's STOREs, or under VSR_DURABLE its SYNCs, are held. It
 *   ends by completing them, by failing the STORE, or by a STOP.
 * - load: the primary's LOAD of a client's record is held; completed RETRY,
 *   the LOAD emitted again counts afresh. A LOAD of entries for a peer whose
 *   messages are lost, once the primary's cache no longer holds them.
 * - room: ROOM 0 while the checkpoint's CAPTURE fails, or its SNAPSHOT_SYNC
 *   ends RETRY; not while it succeeds or is slow. A publication or room back
 *   ends it.
 * - quorum: the backups' STOREs are held; a commit ends it.
 * - recoveries: real state loss, one at a time or together, versus silence;
 *   held RECOVERY requests that make a healthy group look lost.
 * - retired: a member removed by a RECONFIGURE. */

enum { NODES = 3, TIMEOUT = 50, START = 20 };

enum ending { RELEASE, FAIL, STOP };

struct host {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint32_t held[NODES];    /* Effects of these types stay outstanding. */
    uint32_t failing[NODES]; /* Effects of these types fail. */
    uint32_t cut;            /* Messages to these nodes are lost. */
    uint32_t hold_recovery;  /* Hold RECOVERY from these nodes to node 0. */
    uint32_t count;
    bool forbid_report; /* Check every step of the no-report schedules. */
    uint64_t now;       /* The primary's clock. */
    uint64_t clients;
};

static const struct vsr_member members[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership seed = {0, members, 3, 1};

static uint32_t bit(uint32_t n)
{
    return UINT32_C(1) << n;
}

static struct vsr_status status(struct host *h, uint32_t i)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(h->nodes[i]), &result);
    return result;
}

/* The node's flags, checked against its state. */
static uint32_t waiting(struct host *h, uint32_t i)
{
    const struct vsr_status s = status(h, i);
    const uint32_t disk =
        VSR_WAITING_STORE | VSR_WAITING_LOAD | VSR_WAITING_ROOM;
    CHECK((s.waiting & ~(disk | VSR_WAITING_QUORUM | VSR_WAITING_RECOVERIES)) ==
          0);
    if (h->forbid_report)
        CHECK((s.waiting & VSR_WAITING_RECOVERIES) == 0);
    CHECK(vsr_protocol_aside(mem_node_core(h->nodes[i])) ==
          ((s.waiting & disk) != 0));
    if ((s.waiting & VSR_WAITING_QUORUM) != 0)
        CHECK(s.state == VSR_STATE_NORMAL && s.primary == i + 1u);
    if (s.state == VSR_STATE_FAILED || s.state == VSR_STATE_STOPPING ||
        s.state == VSR_STATE_STOPPED || s.state == VSR_STATE_RETIRED)
        CHECK(s.waiting == 0);
    return s.waiting;
}

static struct mem_step checked(struct host *h, uint32_t i, uint32_t before,
                               struct mem_step step)
{
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    if (waiting(h, i) != before)
        CHECK((step.flags & VSR_UPDATE_STATE_CHANGED) != 0);
    return step;
}

static struct mem_step event(struct host *h, uint32_t i,
                             const struct vsr_event *input)
{
    const uint32_t before = waiting(h, i);
    return checked(h, i, before, mem_node_event(h->nodes[i], input));
}

static struct mem_step tick(struct host *h, uint32_t i, uint64_t now)
{
    const struct vsr_event time = {VSR_EVENT_TIME, 0, now, NULL, 0};
    const struct mem_step step = event(h, i, &time);
    CHECK(step.consumed == 1);
    if (i == 0)
        h->now = now;
    return step;
}

static struct mem_step room(struct host *h, uint32_t i, uint64_t entries)
{
    const struct vsr_event room = {VSR_EVENT_ROOM, 0, entries, NULL, 0};
    const struct mem_step step = event(h, i, &room);
    CHECK(step.consumed == 1);
    return step;
}

static bool carries_data(uint32_t type)
{
    return type == VSR_OP_LOAD || type == VSR_OP_APPLY ||
           type == VSR_OP_SNAPSHOT_CAPTURE || type == VSR_OP_SNAPSHOT_FETCH;
}

/* A completion with data is cloned by the host from what it executed, so its
 * step is not seen; any other is notified here and checked. */
static bool complete(struct host *h, uint32_t i, size_t index, int status)
{
    struct mem_node *n = h->nodes[i];
    if (status == VSR_IO_OK && carries_data(mem_node_effect(n, index)->type)) {
        const bool done = mem_node_complete(n, index, VSR_IO_OK);
        (void)waiting(h, i);
        return done;
    }
    if (!mem_node_execute(n, index, status))
        return false;
    const uint32_t before = waiting(h, i);
    return checked(h, i, before, mem_node_notify(n, index, status, NULL))
               .consumed == 1;
}

static int failure(uint32_t type)
{
    return type == VSR_OP_SNAPSHOT_SYNC ? VSR_IO_RETRY : VSR_IO_FAILED;
}

static bool deliver(struct host *h, size_t index)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(h->cluster, index, &to);
    const struct vsr_event message = {VSR_EVENT_MESSAGE, 0, 0, m, 1};
    CHECK(to >= 1 && to <= h->count && m->from >= 1 && m->from <= h->count);
    if (m->type == VSR_MSG_RECOVERY && to == 1 &&
        (h->hold_recovery & bit((uint32_t)m->from - 1)) != 0)
        return false;
    if ((h->cut & bit((uint32_t)to - 1)) != 0 ||
        !mem_node_alive(h->nodes[to - 1])) {
        mem_cluster_drop(h->cluster, index);
        return true;
    }
    if (event(h, (uint32_t)to - 1, &message).consumed == 0)
        return false;
    mem_cluster_drop(h->cluster, index);
    return true;
}

/* Every live node drains and completes what isn't held, and every unheld
 * message is delivered or lost, until nothing moves. Time stands still. */
static void settle(struct host *h)
{
    for (unsigned turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < h->count; i++) {
            if (!mem_node_alive(h->nodes[i]))
                continue;
            const struct mem_step step = event(h, i, NULL);
            progress |=
                step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
            for (size_t j = 0; j < mem_node_effects(h->nodes[i]); j++) {
                const uint32_t type = mem_node_effect(h->nodes[i], j)->type;
                if ((h->held[i] & bit(type)) != 0)
                    continue;
                if (complete(h, i, j,
                             (h->failing[i] & bit(type)) != 0 ? failure(type)
                                                              : VSR_IO_OK)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t k = 0; k < mem_cluster_messages(h->cluster); k++) {
            if (deliver(h, k)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(h->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static size_t held(struct host *h, uint32_t i, uint32_t type)
{
    size_t count = 0;
    for (size_t j = 0; j < mem_node_effects(h->nodes[i]); j++)
        count += mem_node_effect(h->nodes[i], j)->type == type;
    return count;
}

static uint64_t submit_at(struct host *h, uint32_t i)
{
    static const struct vsr_span span = {"waiting", 7};
    static const struct vsr_blob body = {&span, 7, 1, 0};
    const uint64_t client = ++h->clients;
    const struct vsr_request request = {
        {{7, client}, 1}, status(h, i).epoch, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event input = {VSR_EVENT_REQUEST, 0, client, &request, 1};
    CHECK(event(h, i, &input).consumed == 1);
    return client;
}

static void submit(struct host *h)
{
    (void)submit_at(h, 0);
}

static void open_group(struct host *h, uint32_t durability, uint32_t cache,
                       const struct vsr_membership *group, uint64_t retry)
{
    *h = (struct host){.cluster = mem_cluster_create(), .count = group->count};
    for (uint32_t i = 0; i < h->count; i++) {
        struct vsr_options options = mem_options(i + 1, group);
        CHECK(options.view_timeout_ns == TIMEOUT);
        options.durability = durability;
        options.retry_ns = retry;
        if (cache != 0) {
            options.limits.log_cache_entries = cache;
            options.limits.batch_entries = cache / 2;
        }
        h->nodes[i] = mem_cluster_add(h->cluster, &options);
        /* STARTING, before the boot. */
        CHECK(status(h, i).state == VSR_STATE_STARTING);
        CHECK(waiting(h, i) == 0);
    }
    for (uint32_t i = 0; i < h->count; i++)
        tick(h, i, 0);
    settle(h);
    for (uint32_t i = 0; i < h->count; i++) {
        CHECK(status(h, i).state == VSR_STATE_NORMAL);
        CHECK(status(h, i).primary == 1);
        CHECK(waiting(h, i) == 0);
    }
    for (uint64_t now = 5; now <= START; now += 5) {
        tick(h, 0, now);
        settle(h);
    }
}

static void open_host(struct host *h, uint32_t durability, uint32_t cache)
{
    open_group(h, durability, cache, &seed, 5);
}

static void close_host(struct host *h)
{
    mem_cluster_destroy(h->cluster);
}

/* The pattern: a cause from t, TIME t + TIMEOUT - 1 waits for nothing and
 * reports a deadline at most the onset; TIME t + TIMEOUT sets the flag. */
static void onset(struct host *h, uint64_t t, uint32_t flag)
{
    struct mem_step step = tick(h, 0, t + TIMEOUT - 1);
    CHECK(waiting(h, 0) == 0);
    CHECK(step.deadline <= t + TIMEOUT && step.deadline > t + TIMEOUT - 1);
    settle(h);
    CHECK(waiting(h, 0) == 0);
    step = tick(h, 0, t + TIMEOUT);
    CHECK(waiting(h, 0) == flag);
    CHECK((step.flags & VSR_UPDATE_STATE_CHANGED) != 0);
    settle(h);
    CHECK(waiting(h, 0) == flag);
}

static void store(uint32_t durability, uint32_t type, enum ending ending)
{
    struct host h;
    fprintf(stderr, "waiting_status: store, %s, %s held, %s\n",
            durability == VSR_DURABLE ? "durable" : "replicated",
            type == VSR_OP_STORE ? "STORE" : "SYNC",
            ending == RELEASE ? "released"
            : ending == FAIL  ? "failed"
                              : "stopped");
    open_host(&h, durability, 0);
    const uint64_t t = h.now;
    h.held[0] = bit(type);
    submit(&h);
    settle(&h);
    CHECK(held(&h, 0, type) != 0);
    CHECK(waiting(&h, 0) == 0);
    onset(&h, t, VSR_WAITING_STORE);
    if (ending == RELEASE) {
        h.held[0] = 0;
        settle(&h);
        CHECK(waiting(&h, 0) == 0);
        CHECK(status(&h, 0).committed == 1);
    } else if (ending == FAIL) {
        for (size_t j = 0; j < mem_node_effects(h.nodes[0]); j++)
            if (mem_node_effect(h.nodes[0], j)->type == type) {
                CHECK(complete(&h, 0, j, VSR_IO_FAILED));
                break;
            }
        CHECK(status(&h, 0).state == VSR_STATE_FAILED);
        CHECK(waiting(&h, 0) == 0);
        tick(&h, 0, t + 3 * TIMEOUT);
        CHECK(waiting(&h, 0) == 0);
    } else {
        const struct vsr_event stop = {VSR_EVENT_STOP, 0, 0, NULL, 0};
        CHECK(event(&h, 0, &stop).consumed == 1);
        CHECK(status(&h, 0).state == VSR_STATE_STOPPING);
        CHECK(waiting(&h, 0) == 0);
        tick(&h, 0, t + 3 * TIMEOUT);
        CHECK(waiting(&h, 0) == 0);
        h.held[0] = 0;
        settle(&h);
        CHECK(status(&h, 0).state == VSR_STATE_STOPPED);
        CHECK(waiting(&h, 0) == 0);
    }
    close_host(&h);
}

static size_t find_load(struct host *h, uint32_t type)
{
    for (size_t j = 0; j < mem_node_effects(h->nodes[0]); j++) {
        const struct vsr_op *op = mem_node_effect(h->nodes[0], j);
        if (op->type == VSR_OP_LOAD &&
            ((const struct vsr_store_read *)op->data)->type == type)
            return j;
    }
    return SIZE_MAX;
}

/* The boot's LOAD goes out before the first TIME, which comes late: the LOAD
 * counts from that TIME. */
static void boot_load(uint32_t durability)
{
    struct host h = {.cluster = mem_cluster_create(), .count = NODES};
    const uint64_t t = 1000;
    fprintf(stderr, "waiting_status: load, %s, before the first TIME\n",
            durability == VSR_DURABLE ? "durable" : "replicated");
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options(i + 1, &seed);
        options.durability = durability;
        h.nodes[i] = mem_cluster_add(h.cluster, &options);
    }
    h.held[0] = bit(VSR_OP_LOAD);
    event(&h, 0, NULL);
    CHECK(find_load(&h, VSR_LOAD_RECOVERY) != SIZE_MAX);
    const struct mem_step step = tick(&h, 0, t);
    CHECK(waiting(&h, 0) == 0 && step.deadline <= t + TIMEOUT);
    onset(&h, t, VSR_WAITING_LOAD);
    CHECK(status(&h, 0).state == VSR_STATE_STARTING);
    h.held[0] = 0;
    for (uint32_t i = 1; i < NODES; i++)
        tick(&h, i, h.now);
    settle(&h);
    CHECK(status(&h, 0).state == VSR_STATE_NORMAL);
    CHECK(waiting(&h, 0) == 0);
    close_host(&h);
}

/* A request from a new client loads its record. */
static void client_load(uint32_t durability)
{
    struct host h;
    fprintf(stderr, "waiting_status: load, %s, client record\n",
            durability == VSR_DURABLE ? "durable" : "replicated");
    open_host(&h, durability, 0);
    uint64_t t = h.now;
    h.held[0] = bit(VSR_OP_LOAD);
    submit(&h);
    settle(&h);
    CHECK(find_load(&h, VSR_LOAD_CLIENT) != SIZE_MAX);
    onset(&h, t, VSR_WAITING_LOAD);
    /* RETRY ends that LOAD; the one emitted again starts afresh. */
    t = h.now;
    CHECK(complete(&h, 0, find_load(&h, VSR_LOAD_CLIENT), VSR_IO_RETRY));
    CHECK(waiting(&h, 0) == 0);
    settle(&h);
    CHECK(find_load(&h, VSR_LOAD_CLIENT) != SIZE_MAX);
    onset(&h, t, VSR_WAITING_LOAD);
    h.held[0] = 0;
    settle(&h);
    CHECK(waiting(&h, 0) == 0);
    CHECK(status(&h, 0).committed == 1);
    close_host(&h);
}

/* Replica 3 hears nothing while the group commits more entries than the
 * primary's cache holds; the primary then loads them to send them again. */
static void peer_load(uint32_t durability)
{
    struct host h;
    fprintf(stderr, "waiting_status: load, %s, entries for a peer\n",
            durability == VSR_DURABLE ? "durable" : "replicated");
    open_host(&h, durability, 4);
    h.cut = bit(2);
    for (int i = 0; i < 12; i++) {
        submit(&h);
        settle(&h);
    }
    CHECK(status(&h, 0).committed == 12);
    h.held[0] = bit(VSR_OP_LOAD);
    uint64_t t = h.now;
    while (find_load(&h, VSR_LOAD_LOG) == SIZE_MAX) {
        CHECK(h.now < t + TIMEOUT);
        CHECK(waiting(&h, 0) == 0);
        tick(&h, 0, h.now + 1);
        settle(&h);
    }
    /* Replica 3 has acknowledged nothing: the load starts at op 1. */
    const struct vsr_op *load =
        mem_node_effect(h.nodes[0], find_load(&h, VSR_LOAD_LOG));
    CHECK(((const struct vsr_store_read *)load->data)->first == 1);
    t = h.now;
    onset(&h, t, VSR_WAITING_LOAD);
    h.held[0] = 0;
    settle(&h);
    CHECK(waiting(&h, 0) == 0);
    close_host(&h);
}

enum checkpoint { FAILS, SYNC_RETRY, SUCCEEDS, SLOW };

static void no_room(uint32_t durability, enum checkpoint checkpoint,
                    bool publish)
{
    static const char *const names[] = {"CAPTURE fails", "SYNC ends RETRY",
                                        "succeeds", "slow"};
    struct host h;
    fprintf(stderr, "waiting_status: room, %s, checkpoint %s, %s\n",
            durability == VSR_DURABLE ? "durable" : "replicated",
            names[checkpoint], publish ? "published" : "room back");
    open_host(&h, durability, 0);
    submit(&h);
    settle(&h);
    CHECK(status(&h, 0).applied == 1 && status(&h, 0).checkpoint_op == 0);
    if (checkpoint == FAILS)
        h.failing[0] = bit(VSR_OP_SNAPSHOT_CAPTURE);
    if (checkpoint == SYNC_RETRY)
        h.failing[0] = bit(VSR_OP_SNAPSHOT_SYNC);
    if (checkpoint == SLOW)
        h.held[0] = bit(VSR_OP_SNAPSHOT_CAPTURE);
    const uint64_t t = h.now;
    room(&h, 0, 0);
    settle(&h);
    CHECK(waiting(&h, 0) == 0);
    if (checkpoint == SUCCEEDS || checkpoint == SLOW) {
        CHECK(status(&h, 0).checkpoint_op == (checkpoint == SUCCEEDS));
        for (uint64_t now = t + 5; now <= t + 3 * TIMEOUT; now += 5) {
            tick(&h, 0, now);
            settle(&h);
            CHECK(waiting(&h, 0) == 0);
        }
        CHECK(held(&h, 0, VSR_OP_SNAPSHOT_CAPTURE) == (checkpoint == SLOW));
        close_host(&h);
        return;
    }
    /* Each failed checkpoint is taken again after retry_ns. */
    for (uint64_t now = t + 5; now < t + TIMEOUT - 1; now += 5) {
        tick(&h, 0, now);
        settle(&h);
        CHECK(waiting(&h, 0) == 0);
    }
    onset(&h, t, VSR_WAITING_ROOM);
    CHECK(status(&h, 0).checkpoint_op == 0);
    if (publish) {
        h.failing[0] = 0;
        while (status(&h, 0).checkpoint_op == 0) {
            CHECK(waiting(&h, 0) == VSR_WAITING_ROOM);
            CHECK(h.now < t + 3 * TIMEOUT);
            tick(&h, 0, h.now + 5);
            settle(&h);
        }
    } else {
        room(&h, 0, 100);
    }
    CHECK(waiting(&h, 0) == 0);
    close_host(&h);
}

static void quorum(uint32_t durability)
{
    struct host h;
    fprintf(stderr, "waiting_status: quorum, %s\n",
            durability == VSR_DURABLE ? "durable" : "replicated");
    open_host(&h, durability, 0);
    /* Nothing uncommitted: nothing to wait for. */
    struct mem_step step = tick(&h, 0, h.now + 3 * TIMEOUT);
    CHECK(waiting(&h, 0) == 0 && step.deadline > h.now);
    settle(&h);
    const uint64_t t = h.now;
    h.held[1] = h.held[2] = bit(VSR_OP_STORE);
    submit(&h);
    settle(&h);
    CHECK(status(&h, 0).committed == 0);
    onset(&h, t, VSR_WAITING_QUORUM);
    for (uint32_t i = 1; i < NODES; i++)
        CHECK(waiting(&h, i) == 0);
    h.held[1] = h.held[2] = 0;
    settle(&h);
    CHECK(status(&h, 0).committed == 1);
    CHECK(waiting(&h, 0) == 0);
    close_host(&h);
}

/* Op 2 is stable on the primary when replica 2 stores op 1 alone: the commit
 * of op 1 leaves op 2 above it, and counts as an advance. */
static void quorum_advance(uint32_t durability)
{
    struct host h;
    fprintf(stderr, "waiting_status: quorum, %s, commitment advances\n",
            durability == VSR_DURABLE ? "durable" : "replicated");
    open_host(&h, durability, 0);
    const uint64_t t = h.now;
    h.held[1] = h.held[2] = bit(VSR_OP_STORE);
    submit(&h);
    settle(&h);
    tick(&h, 0, t + 20);
    submit(&h);
    settle(&h);
    CHECK(waiting(&h, 0) == 0 && status(&h, 0).committed == 0);
    for (size_t j = 0; j < mem_node_effects(h.nodes[1]); j++)
        if (mem_node_effect(h.nodes[1], j)->type == VSR_OP_STORE) {
            CHECK(complete(&h, 1, j, VSR_IO_OK));
            break;
        }
    settle(&h);
    CHECK(status(&h, 0).committed == 1);
    onset(&h, t + 20, VSR_WAITING_QUORUM);
    CHECK(status(&h, 0).committed == 1);
    h.held[1] = h.held[2] = 0;
    settle(&h);
    CHECK(status(&h, 0).committed == 2);
    CHECK(waiting(&h, 0) == 0);
    close_host(&h);
}

static bool reported(struct host *h, uint32_t i)
{
    return (waiting(h, i) & VSR_WAITING_RECOVERIES) != 0;
}

static bool answered(struct host *h, uint32_t i, uint64_t client)
{
    for (size_t j = 0; j < mem_node_replies(h->nodes[i]); j++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(h->nodes[i], j, &route);
        if (route == client && reply->status == VSR_REPLY_OK)
            return true;
    }
    return false;
}

static void wipe(struct host *h, uint32_t i)
{
    mem_node_crash(h->nodes[i]);
    mem_node_lose_disk(h->nodes[i]);
}

static void restart(struct host *h, uint32_t i)
{
    CHECK(mem_node_restart(h->nodes[i], (struct vsr_id){i + 1, 2}) == VSR_OK);
    CHECK(!reported(h, i));
}

static void time_group(struct host *h, uint64_t now)
{
    for (uint32_t i = 0; i < h->count; i++)
        if (mem_node_alive(h->nodes[i]))
            tick(h, i, now);
    settle(h);
}

static void all_report(struct host *h, bool expected)
{
    for (uint32_t i = 0; i < h->count; i++)
        CHECK(reported(h, i) == expected);
}

enum hearing { NORMAL, ALREADY_CHANGING, THROUGH_CHANGE };

/* The only intact member hears both lost voters even when it has already
 * called for a view change. The lost voters hear each other. */
static void two_losses(uint32_t durability, enum hearing when, uint64_t retry)
{
    struct host h;
    open_group(&h, durability, 0, &seed, retry);
    const uint32_t survivor = when == NORMAL ? 0 : 1;
    uint64_t start = START;
    time_group(&h, start);
    for (uint32_t i = 0; i < NODES; i++)
        if (i != survivor)
            wipe(&h, i);
    if (when == ALREADY_CHANGING) {
        start += TIMEOUT;
        time_group(&h, start);
        CHECK(status(&h, survivor).state == VSR_STATE_VIEW_CHANGE);
    } else {
        CHECK(status(&h, survivor).state == VSR_STATE_NORMAL);
    }
    for (uint32_t i = 0; i < NODES; i++)
        if (i != survivor)
            restart(&h, i);
    settle(&h); /* The recovering peers can hear requests before first TIME. */
    all_report(&h, false);
    time_group(&h, start);
    for (uint32_t i = 0; i < NODES; i++)
        if (i != survivor)
            CHECK(status(&h, i).state == VSR_STATE_RECOVERING);
    for (uint64_t t = start; t < start + TIMEOUT; t += 5) {
        time_group(&h, t);
        all_report(&h, false);
    }
    time_group(&h, start + TIMEOUT - 1);
    all_report(&h, false);
    if (when != NORMAL)
        CHECK(status(&h, survivor).state == VSR_STATE_VIEW_CHANGE);
    for (uint32_t i = 0; i < NODES; i++) {
        const struct mem_step step = tick(&h, i, start + TIMEOUT);
        CHECK(reported(&h, i));
        CHECK((step.flags & VSR_UPDATE_STATE_CHANGED) != 0);
    }
    settle(&h);
    uint64_t clients[NODES];
    for (uint32_t i = 0; i < NODES; i++)
        clients[i] = submit_at(&h, i);
    for (uint64_t t = start + TIMEOUT; t <= start + 3 * TIMEOUT; t += 5) {
        time_group(&h, t);
        all_report(&h, true);
        for (uint32_t i = 0; i < NODES; i++) {
            CHECK(!answered(&h, i, clients[i]));
            CHECK(status(&h, i).committed == 0);
            CHECK(mem_node_history(h.nodes[i], 1) == NULL);
        }
    }
    close_host(&h);
}

static void rolling(uint32_t durability, bool all)
{
    struct host h;
    open_group(&h, durability, 0, &seed, all ? 5 : 80);
    h.forbid_report = true;
    time_group(&h, START);
    /* The first loss alone is recoverable. Lose the next voter as soon as its
     * predecessor is back, with every packet delivered promptly. */
    uint64_t now = START;
    for (uint32_t i = NODES; i > 0; i--) {
        wipe(&h, i - 1);
        restart(&h, i - 1);
        for (uint64_t until = now + 3 * TIMEOUT;; now += 5) {
            CHECK(now < until);
            time_group(&h, now);
            if (status(&h, i - 1).state == VSR_STATE_NORMAL)
                break;
        }
        for (uint32_t j = 0; j < NODES; j++)
            CHECK(status(&h, j).state == VSR_STATE_NORMAL);
        if (!all)
            break;
    }
    for (uint64_t t = now; t <= now + 2 * TIMEOUT; t += 5)
        time_group(&h, t);
    close_host(&h);
}

static void silence(uint32_t durability)
{
    struct host h;
    open_host(&h, durability, 0);
    h.forbid_report = true;
    h.cut = bit(0) | bit(1) | bit(2); /* Three intact, isolated replicas. */
    for (uint64_t t = START; t <= START + 3 * TIMEOUT; t += 5)
        time_group(&h, t);
    for (uint32_t i = 1; i < NODES; i++)
        CHECK(status(&h, i).state == VSR_STATE_VIEW_CHANGE);
    close_host(&h);
}

static void singleton(uint32_t durability, bool hint)
{
    static const struct vsr_membership one = {0, members, 1, 0};
    static const struct vsr_membership later = {1, members, 1, 0};
    struct host h;
    open_group(&h, durability, 0, &one, 5);
    wipe(&h, 0);
    if (hint)
        mem_node_seed(h.nodes[0], &later);
    restart(&h, 0);
    settle(&h); /* No TIME in the new run yet. */
    CHECK(status(&h, 0).state ==
          (hint ? VSR_STATE_WARMING : VSR_STATE_RECOVERING));
    CHECK(!reported(&h, 0));
    const uint64_t start = 1000;
    tick(&h, 0, start);
    if (hint) {
        h.forbid_report = true;
        time_group(&h, start + 2 * TIMEOUT);
    } else {
        onset(&h, start, VSR_WAITING_RECOVERIES);
        CHECK(status(&h, 0).committed == 0);
        const struct vsr_event stop = {VSR_EVENT_STOP, 0, 0, NULL, 0};
        const struct mem_step step = event(&h, 0, &stop);
        CHECK(step.consumed == 1 && step.deadline == VSR_NO_DEADLINE);
        CHECK((step.flags & VSR_UPDATE_STATE_CHANGED) != 0);
        CHECK(!reported(&h, 0));
    }
    close_host(&h);
}

/* A debt-bearing learner in a committed f=0 group warms as a nonmember. */
static void learner(uint32_t durability)
{
    static const struct vsr_membership one = {0, members, 1, 0};
    struct host h;
    open_group(&h, durability, 0, &one, 5);
    submit(&h);
    settle(&h);
    CHECK(status(&h, 0).committed == 1);
    struct vsr_options o = mem_options(2, &one);
    o.durability = durability;
    o.start_mode = VSR_START_RECOVER;
    o.join_role = VSR_MEMBER_FULL;
    h.nodes[h.count++] = mem_cluster_add(h.cluster, &o);
    h.forbid_report = true;
    for (uint64_t t = START; t <= START + 2 * TIMEOUT; t += 5)
        time_group(&h, t);
    CHECK(status(&h, 1).state == VSR_STATE_WARMING);
    CHECK(status(&h, 1).applied == 1);
    close_host(&h);
}

/* The persistent RECOVERING record of a member that already fenced its old
 * epoch says no recovery is owed. Give it no descriptor, and let time pass. */
static void durable_fence(void)
{
    static const struct vsr_membership one = {0, members, 1, 0};
    struct host h;
    open_group(&h, VSR_DURABLE, 0, &one, 5);
    mem_node_crash(h.nodes[0]);
    const struct mem_store *store = mem_node_store(h.nodes[0]);
    const uint64_t durable = mem_store_durable(store);
    struct vsr_hard_state hard = mem_store_recovered(store, durable)->hard;
    CHECK(hard.recovery_owed == 0);
    hard.state = VSR_HARD_RECOVERING;
    const struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    const struct vsr_store tx = {durable + 1, &change, 1, 0};
    mem_node_seed_store(h.nodes[0], &tx);
    h.forbid_report = true;
    restart(&h, 0);
    settle(&h);
    CHECK(status(&h, 0).state == VSR_STATE_RECOVERING);
    for (uint64_t now = START; now <= START + 2 * TIMEOUT; now += 5)
        time_group(&h, now);
    CHECK(status(&h, 0).state == VSR_STATE_RECOVERING);
    CHECK(status(&h, 0).stored_sequence == tx.sequence);
    close_host(&h);
}

static const struct vsr_message *held_recovery(struct host *h, uint32_t i)
{
    for (size_t k = 0; k < mem_cluster_messages(h->cluster); k++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(h->cluster, k, &to);
        if (m->type == VSR_MSG_RECOVERY && m->from == i + 1 && to == 1)
            return m;
    }
    CHECK(false);
    return NULL;
}

static void recovery_copy(struct host *h, const struct vsr_message *m)
{
    const struct vsr_event input = {VSR_EVENT_MESSAGE, 0, 0, m, 1};
    CHECK(event(h, 0, &input).consumed == 1);
    settle(h);
}

/* The primary sees late copies of requests it answered during two successful
 * recoveries. Hold the original packets in the network, not the recovering
 * process or the primary. A slow retry lets held evidence survive an onset. */
static void late_requests(uint32_t durability)
{
    enum { RETRY = 80, FRESHNESS = 2 * RETRY };
    struct host h;
    open_group(&h, durability, 0, &seed, RETRY);
    time_group(&h, START);
    h.hold_recovery = bit(1) | bit(2);
    for (uint32_t i = 1; i < NODES; i++) {
        wipe(&h, i);
        restart(&h, i);
        tick(&h, i, START);
        settle(&h);
        CHECK(status(&h, i).state == VSR_STATE_RECOVERING);
        recovery_copy(&h, held_recovery(&h, i));
        CHECK(status(&h, i).state == VSR_STATE_NORMAL);
    }
    /* Jump past the first interval without polling at its onset. Old evidence
     * must not contribute to a new interval just because messages now arrive. */
    tick(&h, 0, START + FRESHNESS + 1);
    CHECK(!reported(&h, 0));
    settle(&h);
    recovery_copy(&h, held_recovery(&h, 1));
    recovery_copy(&h, held_recovery(&h, 1));
    struct vsr_message other = *held_recovery(&h, 2);
    other.cluster.lo++;
    recovery_copy(&h, &other);
    other = *held_recovery(&h, 2);
    other.epoch++;
    recovery_copy(&h, &other);
    other = *held_recovery(&h, 2);
    other.from = NODES + 1;
    recovery_copy(&h, &other);
    other.from = 1;
    recovery_copy(&h, &other);
    tick(&h, 0, h.now + TIMEOUT);
    CHECK(!reported(&h, 0)); /* One ID, however many times we hear it. */
    settle(&h);
    const uint64_t start = h.now;
    recovery_copy(&h, held_recovery(&h, 2));
    tick(&h, 0, start + 20);
    settle(&h);
    recovery_copy(&h, held_recovery(&h, 1)); /* Refresh, not a new onset. */
    onset(&h, start, VSR_WAITING_RECOVERIES);
    CHECK(status(&h, 0).state == VSR_STATE_NORMAL);
    CHECK(status(&h, 0).primary == 1);
    const uint64_t client = submit_at(&h, 0);
    settle(&h);
    CHECK(answered(&h, 0, client));
    CHECK(status(&h, 0).committed == 1 && reported(&h, 0));
    /* The second observation expires first and breaks the threshold. */
    const uint64_t end = start + FRESHNESS;
    struct mem_step step = tick(&h, 0, end - 1);
    CHECK(reported(&h, 0) && step.deadline == end);
    settle(&h);
    step = tick(&h, 0, end);
    CHECK(!reported(&h, 0) && step.deadline > end);
    CHECK((step.flags & VSR_UPDATE_STATE_CHANGED) != 0);

    /* Another late request starts a new interval. Replacing the epoch while
     * reporting clears it without waiting for either observation to expire. */
    recovery_copy(&h, held_recovery(&h, 1));
    recovery_copy(&h, held_recovery(&h, 2));
    onset(&h, end, VSR_WAITING_RECOVERIES);
    const struct vsr_membership next = {1, members, 3, 1};
    const struct vsr_request request = {
        {{8, 1}, 1}, 0, VSR_REQUEST_RECONFIGURE, 0, &next};
    const struct vsr_event input = {VSR_EVENT_REQUEST, 0, 100, &request, 1};
    CHECK(event(&h, 0, &input).consumed == 1);
    settle(&h);
    CHECK(status(&h, 0).epoch == 1 && !reported(&h, 0));
    h.forbid_report = true;
    recovery_copy(&h, held_recovery(&h, 1));
    recovery_copy(&h, held_recovery(&h, 2));
    tick(&h, 0, h.now + TIMEOUT);
    settle(&h);
    close_host(&h);
}

/* Replica 3 is removed, and waits for nothing however long it is given TIME.
 * It retires only once its own STOREs are safe, so nothing of its own is out
 * then: this pins the state, not an onset passed in it. */
static void retired(uint32_t durability)
{
    static const struct vsr_membership next = {1, members, 2, 0};
    struct host h;
    fprintf(stderr, "waiting_status: retired, %s\n",
            durability == VSR_DURABLE ? "durable" : "replicated");
    open_host(&h, durability, 0);
    const struct vsr_request request = {
        {{8, 1}, 1}, 0, VSR_REQUEST_RECONFIGURE, 0, &next};
    const struct vsr_event input = {VSR_EVENT_REQUEST, 0, 1, &request, 1};
    CHECK(event(&h, 0, &input).consumed == 1);
    settle(&h);
    CHECK(status(&h, 2).state == VSR_STATE_RETIRED);
    for (uint64_t now = 5; now <= 3 * TIMEOUT; now += 5) {
        tick(&h, 2, now);
        settle(&h);
        CHECK(waiting(&h, 2) == 0);
    }
    close_host(&h);
}

int main(int argc, char **argv)
{
    static const uint32_t modes[] = {VSR_DURABLE, VSR_REPLICATED};
    CHECK(argc <= 2);
    const char *only = argc == 2 ? argv[1] : "";
    bool ran = false;
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (argc == 1 || strcmp(name, only) == 0) {                            \
            fprintf(stderr, "waiting_status: %s, %s\n", name,                  \
                    d == VSR_DURABLE ? "durable" : "replicated");              \
            ran = true;                                                        \
            call;                                                              \
        }                                                                      \
    } while (0)
    for (size_t m = 0; m < 2; m++) {
        const uint32_t d = modes[m];
        RUN("two losses NORMAL", two_losses(d, NORMAL, 5));
        RUN("two losses VIEW_CHANGE", two_losses(d, ALREADY_CHANGING, 80));
        RUN("two losses through view change",
            two_losses(d, THROUGH_CHANGE, 80));
        RUN("two losses long retry", two_losses(d, NORMAL, UINT64_MAX / 2 + 1));
        RUN("one loss", rolling(d, false));
        RUN("rolling", rolling(d, true));
        RUN("silence", silence(d));
        RUN("singleton", singleton(d, false));
        RUN("seed hint", singleton(d, true));
        RUN("learner", learner(d));
        if (d == VSR_DURABLE)
            RUN("durable fence", durable_fence());
        RUN("late requests", late_requests(d));
        if (argc == 2)
            continue;
        store(d, VSR_OP_STORE, RELEASE);
        if (d == VSR_DURABLE)
            store(d, VSR_OP_SYNC, RELEASE);
        store(d, VSR_OP_STORE, FAIL);
        store(d, VSR_OP_STORE, STOP);
        boot_load(d);
        client_load(d);
        peer_load(d);
        no_room(d, FAILS, true);
        no_room(d, FAILS, false);
        no_room(d, SYNC_RETRY, true);
        no_room(d, SYNC_RETRY, false);
        no_room(d, SUCCEEDS, false);
        no_room(d, SLOW, false);
        quorum(d);
        quorum_advance(d);
        retired(d);
    }
#undef RUN
    CHECK(ran);
    return 0;
}
