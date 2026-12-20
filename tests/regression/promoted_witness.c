#include "config.h"

#include "checkpoint.h"
#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A witness that an epoch makes a full member needs a donor's checkpoint for the
 * application's state, and its own log may begin past what that one covers. It
 * was found by reading src/transition.c against its design.
 *
 * Members 1 to 3 are full and HEIR is the witness. Two of the full members have
 * a checkpoint at op ANCHOR, so the witness has anchored it and trimmed its log,
 * and the third one, which the witness asks, has one at op 1. With that one the
 * entries in between would be missing, and the memory store refuses it (H5 of
 * docs/design/harnesses.md). Now the witness takes no offer that doesn't reach
 * its log, and a full member that is asked takes a checkpoint that does
 * (decisions/promoted-witness-waits-for-checkpoint):
 *
 * - "next donor": the first donor's capture never ends, and the next one has a
 *   checkpoint that reaches;
 * - "nobody reaches": the holders of the anchor left with the epoch before, and
 *   the group is idle;
 * - "removed donor": the same, and the epoch removes the only donor;
 * - "view change": the donor has lost its primary and needs the heir's vote;
 * - "untrimmed": the heir crashed before it trimmed, so its log begins at op 1,
 *   and the donor has no checkpoint at all;
 * - "late trim": the offer comes when the TRIM is on media and the heir hasn't
 *   looked yet;
 * - "late with no room": the heir misses the promotion until the full peers
 *   are STEADY and starts to rebuild with no room for an entry;
 * - "recovery": the heir lost its vote in a restart, and only the primary
 *   offers;
 * - "asked": which requests a full member takes a checkpoint for, and how many.
 *
 * The network delivers no CHECKPOINT in an all-full epoch. The anchor in
 * the old epoch still needs distinct full members' announcements.
 */

enum { NODES = 4, HEIR = 4, ANCHOR = 6, STRANGER = 9 };

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES + 1];
    bool cut[NODES + 1][NODES + 1];
    uint64_t now;
    uint64_t clients; /* Requests sent so far, each by a client of its own. */
    uint64_t
        all_full_epoch; /* Nonzero when an epoch promotes the last witness. */
    bool no_room;
    bool fetch_without_room;
    uint64_t held;     /* The member whose CAPTURE doesn't end, or 0. */
    bool hold_trim;    /* The heir's TRIM doesn't end. */
    uint64_t unheard;  /* The member whose CHECKPOINT the heir never gets. */
    bool deaf;         /* Nothing reaches the heir but a PREPARE. */
    uint64_t restored; /* The op of the heir's last RESTORE. */
    uint32_t captures[NODES + 1];
    uint32_t captured_in[NODES + 1]; /* The member's state at the last one. */
    /* Offers that reached the heir in the last epoch and didn't reach its log. */
    uint32_t short_offers[NODES + 1];
} g;

static struct vsr_status status(uint64_t id)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(g.nodes[id]), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool alive(uint64_t id)
{
    return g.nodes[id] != NULL && mem_node_alive(g.nodes[id]);
}

static const struct vsr_recovered *stored(uint64_t id)
{
    const struct mem_store *store = mem_node_store(g.nodes[id]);
    const struct vsr_recovered *record =
        mem_store_recovered(store, mem_store_readable(store));
    CHECK(record != NULL);
    return record;
}

static void link(uint64_t a, uint64_t b, bool up)
{
    g.cut[a][b] = g.cut[b][a] = !up;
}

/* What the heir stores never leaves a gap behind its checkpoint. */
static void watch_store(const struct vsr_store *store)
{
    for (uint32_t i = 0; i < store->count; i++) {
        const struct vsr_change *change = &store->changes[i];
        CHECK(!g.no_room || change->type != VSR_STORE_APPEND);
        if (change->type != VSR_STORE_RESTORE_CHECKPOINT)
            continue;
        g.restored = ((const struct vsr_checkpoint *)change->data)->op;
        CHECK(g.restored >= ANCHOR);
    }
}

static bool trims(const struct vsr_op *op)
{
    if (op->type != VSR_OP_STORE)
        return false;
    const struct vsr_store *store = op->data;
    for (uint32_t i = 0; i < store->count; i++)
        if (store->changes[i].type == VSR_STORE_TRIM)
            return true;
    return false;
}

static bool complete(uint64_t id, size_t index)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[id], index);
    const bool capture = op->type == VSR_OP_SNAPSHOT_CAPTURE;
    if ((capture && id == g.held) || (id == HEIR && g.hold_trim && trims(op)))
        return false;
    if (id == HEIR && op->type == VSR_OP_STORE)
        watch_store(op->data);
    if (id == HEIR && op->type == VSR_OP_SNAPSHOT_FETCH && g.no_room &&
        status(HEIR).epoch == g.all_full_epoch)
        g.fetch_without_room = true;
    if (!mem_node_complete(g.nodes[id], index, VSR_IO_OK))
        return false;
    if (capture) {
        g.captures[id]++;
        g.captured_in[id] = status(id).state;
    }
    return true;
}

static void watch_offer(const struct vsr_message *message)
{
    const struct vsr_log_state *offer = NULL;
    if (message->type == VSR_MSG_NEW_STATE)
        offer = &((const struct vsr_state_chunk *)message->body)->state;
    else if (message->type == VSR_MSG_RECOVERY_RESPONSE)
        offer = ((const struct vsr_recovery *)message->body)->state;
    if (offer != NULL && status(HEIR).role == VSR_MEMBER_WITNESS &&
        (offer->checkpoint == NULL || offer->checkpoint->op < ANCHOR))
        g.short_offers[message->from]++;
}

static bool step_messages(void)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(g.cluster, i, &to);
        if (to > NODES || !alive(to) || g.cut[message->from][to] ||
            (message->type == VSR_MSG_CHECKPOINT &&
             ((g.all_full_epoch != 0 && message->epoch == g.all_full_epoch) ||
              (to == HEIR && message->from == g.unheard)))) {
            mem_cluster_drop(g.cluster, i);
            return true;
        }
        if (to == HEIR && g.deaf && message->type != VSR_MSG_PREPARE)
            continue;
        if (to == HEIR)
            watch_offer(message);
        if (mem_cluster_deliver(g.cluster, i))
            return true;
    }
    return false;
}

/* Runs the live members until nothing moves. Time stands still. */
static void drive(void)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint64_t id = 1; id <= NODES; id++) {
            if (!alive(id))
                continue;
            const struct mem_step step = mem_node_event(g.nodes[id], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            for (size_t j = 0; j < mem_node_effects(g.nodes[id]); j++) {
                if (complete(id, j)) {
                    progress = true;
                    break;
                }
            }
        }
        if (step_messages())
            progress = true;
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(uint64_t id)
{
    if (!alive(id))
        return;
    for (unsigned attempt = 0; attempt < 10000; attempt++)
        if (mem_node_time(g.nodes[id], g.now).consumed == 1)
            return;
    CHECK(false);
}

static void pass(uint64_t time)
{
    for (uint64_t end = g.now + time; g.now < end;) {
        g.now += 5;
        for (uint64_t id = 1; id <= NODES; id++)
            tick(id);
        drive();
    }
}

static void submit(uint64_t to, uint32_t type, const void *body)
{
    g.clients++;
    const struct vsr_request request = {
        {{7, g.clients}, 1}, status(to).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, g.clients, &request,
                                    1};
    CHECK(mem_node_event(g.nodes[to], &event).consumed == 1);
    drive();
}

/* The n-th request sent becomes op n. */
static void command(uint64_t to)
{
    const struct vsr_span span = {"heir", 4};
    const struct vsr_blob body = {&span, 4, 1, 0};
    submit(to, VSR_REQUEST_COMMAND, &body);
    CHECK(status(to).committed == g.clients && status(to).applied == g.clients);
}

static void reconfigure(uint64_t to, uint64_t epoch,
                        const struct vsr_member *members, uint32_t count,
                        uint32_t faults)
{
    const struct vsr_membership next = {epoch, members, count, faults};
    g.all_full_epoch = epoch;
    for (uint32_t i = 0; i < count; i++)
        if (members[i].role == VSR_MEMBER_WITNESS)
            g.all_full_epoch = 0;
    submit(to, VSR_REQUEST_RECONFIGURE, &next);
    CHECK(status(to).epoch == epoch && status(to).committed == g.clients);
}

static void hint(uint64_t id)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(g.nodes[id], &event).consumed == 1);
    drive();
}

static void create(uint32_t durability, uint32_t count)
{
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_FULL, 0},
                                                {HEIR, VSR_MEMBER_WITNESS, 0}};
    const struct vsr_membership group = {0, members + (NODES - count), count,
                                         1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t id = group.members[i].id;
        struct vsr_options options = mem_options(id, &group);
        options.durability = durability;
        if (id == HEIR)
            options.limits.work_per_step = 1;
        g.nodes[id] = mem_cluster_add(g.cluster, &options);
        tick(id);
    }
    drive();
}

/* Every full member but `behind` takes a checkpoint at ANCHOR, and `behind` took
 * one at op 1. The witness anchors the newer one and trims up to it. */
static void anchor(uint32_t durability, uint64_t behind)
{
    create(durability, NODES);
    command(1);
    pass(20);
    hint(behind);
    while (g.clients < ANCHOR)
        command(1);
    pass(20);
    for (uint64_t id = 1; id < HEIR; id++)
        if (id != behind)
            hint(id);
    pass(20);
    for (uint64_t id = 1; id < HEIR; id++)
        CHECK(status(id).checkpoint_op == (id == behind ? 1 : ANCHOR));
    CHECK(status(HEIR).checkpoint_op == ANCHOR);
    CHECK(stored(HEIR)->log_begin == ANCHOR + 1);
    memset(g.captures, 0, sizeof(g.captures));
}

/* The heir is a full member with the whole history: its log goes on where its
 * checkpoint ends, and its application has executed every entry. */
static bool arrived(void)
{
    const struct vsr_status heir = status(HEIR);
    return heir.state == VSR_STATE_NORMAL && heir.role == VSR_MEMBER_FULL &&
           heir.configuration->phase == VSR_EPOCH_STEADY &&
           heir.applied == g.clients;
}

static void await_heir(void)
{
    for (unsigned round = 0; !arrived(); round++) {
        CHECK(round < 200);
        pass(5);
    }
    const struct vsr_recovered *log = stored(HEIR);
    const struct mem_store *store = mem_node_store(g.nodes[HEIR]);
    CHECK(log->checkpoint != NULL && log->checkpoint->op >= ANCHOR);
    CHECK(log->log_begin <= log->checkpoint->op + 1);
    CHECK(log->log_end == g.clients + 1);
    for (uint64_t op = log->log_begin; op < log->log_end; op++)
        CHECK(mem_store_entry(store, log->sequence, op) != NULL);
    CHECK(mem_node_applied(g.nodes[HEIR]) == g.clients);
    for (uint64_t op = 1; op <= g.clients; op++) {
        const struct vsr_entry *entry = mem_node_history(g.nodes[HEIR], op);
        CHECK(entry != NULL && entry->request.client.lo == op);
    }
    CHECK(g.restored == log->checkpoint->op);
}

/* The group goes on with the heir, and no member takes a second checkpoint for
 * the epoch, however much it applies. */
static void finish(uint64_t primary)
{
    await_heir();
    command(primary);
    pass(100);
    CHECK(arrived());
    CHECK(mem_node_checksum(g.nodes[HEIR]) ==
          mem_node_checksum(g.nodes[primary]));
    for (uint64_t id = 1; id <= NODES; id++)
        CHECK(g.captures[id] <= 1);
    CHECK(g.captures[HEIR] == 0);
    mem_cluster_destroy(g.cluster);
}

static const struct vsr_member all_full[] = {{1, VSR_MEMBER_FULL, 0},
                                             {2, VSR_MEMBER_FULL, 0},
                                             {3, VSR_MEMBER_FULL, 0},
                                             {HEIR, VSR_MEMBER_FULL, 0}};

static void next_donor(uint32_t durability)
{
    anchor(durability, 1);
    g.held = 1;
    link(2, HEIR, false);
    link(3, HEIR, false);
    const struct vsr *donor = mem_node_core(g.nodes[2]);
    CHECK(vsr_checkpoint_deadline(donor) > g.now);
    CHECK(vsr_checkpoint_deadline(donor) != VSR_NO_DEADLINE);
    reconfigure(1, 1, all_full, 4, 1);
    CHECK(status(2).epoch == 1 && status(2).state == VSR_STATE_NORMAL);
    /* Before the old timer expires, it already has no work in this epoch. */
    CHECK(vsr_checkpoint_deadline(donor) == VSR_NO_DEADLINE);
    pass(20);
    CHECK(g.short_offers[1] != 0 && g.captures[1] == 0);
    CHECK(status(HEIR).epoch == 1 && status(HEIR).role == VSR_MEMBER_WITNESS);
    CHECK(status(HEIR).checkpoint_op == ANCHOR && g.restored == 0);
    link(2, HEIR, true);
    link(3, HEIR, true);
    await_heir();
    CHECK(g.restored == ANCHOR && g.captures[1] == 0);
    g.held = 0;
    /* The next command needs the heir's vote. */
    mem_node_crash(g.nodes[3]);
    finish(1);
}

/* The other three install without the heir. While the heir is still in the
 * old epoch, reserve space for maintenance but no new entries. It can take
 * a donor's checkpoint through the missed boundary instead of appending it. */
static void late_with_no_room(uint32_t durability)
{
    struct mem_node *heir;
    anchor(durability, 1);
    heir = g.nodes[HEIR];
    /* Keep an entry after the old anchor for the restored snapshot to cover. */
    command(1);
    pass(20);
    CHECK(stored(HEIR)->log_begin == ANCHOR + 1);
    CHECK(stored(HEIR)->hard.committed == ANCHOR + 1);
    for (uint64_t id = 1; id < HEIR; id++)
        link(id, HEIR, false);
    reconfigure(1, 1, all_full, 4, 1);
    pass(20);
    for (uint64_t id = 1; id < HEIR; id++)
        CHECK(status(id).configuration->phase == VSR_EPOCH_STEADY);
    CHECK(status(HEIR).epoch == 0);
    CHECK(mem_node_room(heir, 0).consumed == 1);
    g.no_room = true;
    for (uint64_t id = 1; id < HEIR; id++)
        link(id, HEIR, true);
    await_heir();
    CHECK(g.restored == status(HEIR).configuration->boundary);
    CHECK(g.fetch_without_room);
    CHECK(mem_node_room(heir, UINT64_MAX).consumed == 1);
    g.no_room = false;
    /* The late member now supplies a vote needed for new work. */
    mem_node_crash(g.nodes[3]);
    finish(1);
}

/* Member 1 goes on alone with the witness, then the next epoch makes that one a
 * full member, with member 1 or instead of it. */
static void nobody_reaches(uint32_t durability, bool removed)
{
    static const struct vsr_member pair[] = {{1, VSR_MEMBER_FULL, 0},
                                             {HEIR, VSR_MEMBER_WITNESS, 0}};
    static const struct vsr_member heirs[] = {{1, VSR_MEMBER_FULL, 0},
                                              {HEIR, VSR_MEMBER_FULL, 0}};
    anchor(durability, 1);
    reconfigure(1, 1, pair, 2, 0);
    pass(100);
    CHECK(status(2).state == VSR_STATE_RETIRED);
    CHECK(status(3).state == VSR_STATE_RETIRED);
    CHECK(status(HEIR).checkpoint_op == ANCHOR);
    CHECK(status(1).checkpoint_op == 1 && g.captures[1] == 0);
    reconfigure(1, 2, heirs + removed, removed ? 1 : 2, 0);
    await_heir();
    CHECK(g.short_offers[1] != 0 && g.captures[1] == 1);
    CHECK(g.restored == status(HEIR).configuration->boundary);
    finish(removed ? HEIR : 1);
}

/* Member 3 leaves, the primary crashes, and member 2 can't change view with
 * itself alone. A hint it gets meanwhile is none of the heir's requests. */
static void view_change(uint32_t durability, bool hinted)
{
    static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                                {2, VSR_MEMBER_FULL, 0},
                                                {HEIR, VSR_MEMBER_FULL, 0}};
    anchor(durability, 2);
    for (uint64_t id = 1; id < HEIR; id++)
        link(id, HEIR, false);
    reconfigure(1, 1, members, 3, 1);
    pass(20);
    CHECK(status(2).configuration->phase == VSR_EPOCH_STEADY);
    CHECK(status(2).applied == g.clients && status(HEIR).epoch == 0);
    mem_node_crash(g.nodes[1]);
    pass(100);
    CHECK(status(2).state == VSR_STATE_VIEW_CHANGE);
    if (hinted) {
        hint(2);
        pass(20);
    }
    CHECK(status(2).checkpoint_op == 1 && g.captures[2] == 0);
    link(2, HEIR, true);
    await_heir();
    CHECK(g.short_offers[2] != 0 && g.captures[2] == 1);
    CHECK(g.captured_in[2] == VSR_STATE_VIEW_CHANGE);
    CHECK(g.restored == status(HEIR).configuration->boundary);
    for (unsigned round = 0; status(2).state != VSR_STATE_NORMAL; round++) {
        CHECK(round < 100);
        pass(5);
    }
    CHECK(status(2).primary == 2 && status(HEIR).view == status(2).view);
    finish(2);
}

/* Without a checkpoint the heir would begin at genesis, and its own anchor would
 * then let go of the log before the application has read it. */
static void untrimmed(void)
{
    create(VSR_DURABLE, NODES);
    while (g.clients < ANCHOR)
        command(1);
    pass(20);
    g.hold_trim = true;
    hint(2);
    hint(3);
    pass(20);
    mem_node_crash(g.nodes[HEIR]);
    g.hold_trim = false;
    for (uint64_t id = 1; id < HEIR; id++)
        link(id, HEIR, false);
    CHECK(mem_node_restart(g.nodes[HEIR], (struct vsr_id){HEIR, 2}) == VSR_OK);
    g.held = 1;
    memset(g.captures, 0, sizeof(g.captures));
    reconfigure(1, 1, all_full, 4, 1);
    link(1, HEIR, true);
    for (unsigned round = 0; g.short_offers[1] < 2; round++) {
        CHECK(round < 100);
        pass(5);
    }
    CHECK(status(HEIR).checkpoint_op == ANCHOR && stored(HEIR)->log_begin == 1);
    CHECK(g.restored == 0 && status(1).checkpoint_op == 0);
    link(2, HEIR, true);
    link(3, HEIR, true);
    g.held = 0;
    finish(1);
}

/* The heir takes a completion once its earlier output is out. */
static void end_store(size_t index)
{
    for (unsigned turn = 0; !complete(HEIR, index); turn++)
        CHECK(turn < 100);
}

/* Steps the heir alone until it has two STOREs out, and ends both at once: the
 * second one's completion comes first. */
static void store_two(void)
{
    struct mem_node *heir = g.nodes[HEIR];
    size_t found[2] = {0, 0};
    for (unsigned turn = 0, count = 0; count < 2; turn++) {
        CHECK(turn < 100);
        (void)mem_node_event(heir, NULL);
        count = 0;
        for (size_t i = 0; i < mem_node_effects(heir); i++)
            if (mem_node_effect(heir, i)->type == VSR_OP_STORE && count < 2)
                found[count++] = i;
    }
    CHECK(mem_node_execute(heir, found[0], VSR_IO_OK));
    end_store(found[1]);
    end_store(found[0]);
}

static bool queued(uint64_t to, uint32_t type)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t target;
        const struct vsr_message *message =
            mem_cluster_message(g.cluster, i, &target);
        if (target == to && message->type == type)
            return true;
    }
    return false;
}

/* Hands the heir the oldest message of this type that waits for it. */
static void hand(uint64_t from, uint32_t type)
{
    size_t i = 0;
    uint64_t to;
    for (;; i++) {
        CHECK(i < mem_cluster_messages(g.cluster));
        const struct vsr_message *message =
            mem_cluster_message(g.cluster, i, &to);
        if (to == HEIR && message->from == from && message->type == type)
            break;
    }
    watch_offer(mem_cluster_message(g.cluster, i, &to));
    for (unsigned turn = 0; !mem_cluster_deliver(g.cluster, i); turn++) {
        CHECK(turn < 100);
        (void)mem_node_event(g.nodes[HEIR], NULL);
    }
}

/* The heir does one thing in a step. The STORE that publishes its anchor and the
 * one that commits the boundary end together, and so do its TRIM and the one
 * that enters the epoch. It asks member 1, and has the answer before it looks at
 * the TRIM. */
static void late_trim(void)
{
    create(VSR_REPLICATED, NODES);
    g.unheard = 1;
    command(1);
    pass(20);
    hint(1);
    while (g.clients < ANCHOR)
        command(1);
    pass(20);
    g.deaf = true;
    hint(2);
    hint(3);
    reconfigure(1, 1, all_full, 4, 1);
    g.held = 1;
    CHECK(status(HEIR).committed == ANCHOR && status(HEIR).checkpoint_op == 0);
    CHECK(stored(HEIR)->log_end == ANCHOR + 2);

    hand(2, VSR_MSG_CHECKPOINT);
    hand(3, VSR_MSG_CHECKPOINT);
    hand(1, VSR_MSG_COMMIT);
    store_two();
    store_two();
    CHECK(status(HEIR).checkpoint_op == ANCHOR && status(HEIR).epoch == 1);
    CHECK(stored(HEIR)->log_begin == ANCHOR + 1);
    memset(g.captures, 0, sizeof(g.captures));
    for (unsigned turn = 0; !queued(1, VSR_MSG_GET_STATE); turn++) {
        CHECK(turn < 100);
        (void)mem_node_event(g.nodes[HEIR], NULL);
        if (mem_node_effects(g.nodes[HEIR]) != 0)
            (void)complete(HEIR, 0);
    }
    for (unsigned turn = 0; !queued(HEIR, VSR_MSG_NEW_STATE); turn++) {
        CHECK(turn < 100);
        (void)mem_node_event(g.nodes[1], NULL);
        for (size_t i = 0; i < mem_node_effects(g.nodes[1]); i++)
            if (complete(1, i))
                break;
        (void)step_messages();
    }
    hand(1, VSR_MSG_NEW_STATE);
    CHECK(g.short_offers[1] == 1 && g.restored == 0);
    g.deaf = false;
    g.held = 0;
    finish(1);
}

/* Under VSR_REPLICATED a member that restarts owes a quorum recovery, with the
 * log and the anchor that its disk kept. */
static void recovery(void)
{
    anchor(VSR_REPLICATED, 1);
    mem_node_flush(g.nodes[HEIR]);
    mem_node_crash(g.nodes[HEIR]);
    reconfigure(1, 1, all_full, 4, 1);
    CHECK(mem_node_restart(g.nodes[HEIR], (struct vsr_id){HEIR, 2}) == VSR_OK);
    tick(HEIR);
    drive();
    CHECK(status(HEIR).checkpoint_op == ANCHOR);
    await_heir();
    CHECK(g.short_offers[1] != 0 && g.captures[1] == 1);
    CHECK(g.restored == status(HEIR).configuration->boundary);
    finish(1);
}

/* Member 2 gets a request for its history and some time. */
static void ask(uint64_t from, uint32_t type)
{
    static uint64_t nonce;
    const struct vsr_fetch fetch = {
        .nonce = {{from, 1}, ++nonce}, .max_bytes = 4096, .max_entries = 1};
    const struct vsr_recovery recovery = {fetch.nonce, NULL};
    const struct vsr_status asked = status(2);
    const struct vsr_message message = {
        mem_options(2, asked.configuration->current).cluster,
        asked.epoch,
        asked.view,
        from,
        type,
        0,
        0,
        type == VSR_MSG_GET_STATE ? (const void *)&fetch
                                  : (const void *)&recovery};
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &message, 1};
    CHECK(mem_node_event(g.nodes[2], &event).consumed == 1);
    drive();
    pass(20);
}

static void asked(uint32_t type)
{
    static const struct vsr_member members[] = {{2, VSR_MEMBER_FULL, 0},
                                                {3, VSR_MEMBER_FULL, 0},
                                                {HEIR, VSR_MEMBER_WITNESS, 0}};
    create(VSR_DURABLE, 3);
    command(2);
    ask(3, type); /* The first group has no boundary to cover. */
    CHECK(g.captures[2] == 0);

    reconfigure(2, 1, members, 3, 1);
    pass(50);
    ask(HEIR, type);
    ask(STRANGER, type);
    CHECK(g.captures[2] == 0);
    ask(3, type);
    CHECK(g.captures[2] == 1 && status(2).checkpoint_op == 2);
    command(2);
    ask(3, type);
    CHECK(g.captures[2] == 1);

    /* One that the host asked for past the boundary serves as well. */
    reconfigure(2, 2, members, 3, 1);
    pass(50);
    hint(2);
    CHECK(g.captures[2] == 2 && status(2).checkpoint_op == 4);
    command(2);
    ask(3, type);
    CHECK(g.captures[2] == 2);

    /* A request of one epoch isn't one of the next. */
    reconfigure(2, 3, members, 3, 1);
    pass(50);
    CHECK(g.captures[2] == 2);
    ask(3, type);
    CHECK(g.captures[2] == 3 && status(2).checkpoint_op == 6);
    CHECK(g.captures[3] == 0 && g.captures[HEIR] == 0);
    mem_cluster_destroy(g.cluster);
}

int main(int argc, char **argv)
{
    /* With an argument, only the cases whose name starts with it. */
    const char *only = argc > 1 ? argv[1] : "";
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (strncmp(name, only, strlen(only)) == 0) {                          \
            printf("%s\n", name);                                              \
            (void)fflush(stdout);                                              \
            call;                                                              \
        }                                                                      \
    } while (0)
    RUN("next donor durable", next_donor(VSR_DURABLE));
    RUN("next donor replicated", next_donor(VSR_REPLICATED));
    RUN("late with no room durable", late_with_no_room(VSR_DURABLE));
    RUN("late with no room replicated", late_with_no_room(VSR_REPLICATED));
    RUN("nobody reaches durable", nobody_reaches(VSR_DURABLE, false));
    RUN("nobody reaches replicated", nobody_reaches(VSR_REPLICATED, false));
    RUN("removed donor durable", nobody_reaches(VSR_DURABLE, true));
    RUN("removed donor replicated", nobody_reaches(VSR_REPLICATED, true));
    RUN("view change durable", view_change(VSR_DURABLE, false));
    RUN("view change replicated", view_change(VSR_REPLICATED, false));
    RUN("view change hinted", view_change(VSR_DURABLE, true));
    RUN("untrimmed", untrimmed());
    RUN("late trim", late_trim());
    RUN("recovery", recovery());
    RUN("asked by GET_STATE", asked(VSR_MSG_GET_STATE));
    RUN("asked by RECOVERY", asked(VSR_MSG_RECOVERY));
    return 0;
}
