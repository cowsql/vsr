#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* Regression for `tests/fuzzy/cluster 117 1 600 quiet 160`.
 *
 * A committed CHECK_EPOCH for a new epoch can't be applied before that epoch is
 * STEADY here, which needs the replica's transfer or restart to have ended. One
 * that waited until every committed entry was applied never ended.
 *
 * The log of every case is the same: two commands, the RECONFIGURE
 * into epoch 1, two commands, a CHECK_EPOCH for epoch 1, and two commands.
 *
 * - transfers: the last member copies all of it, and ends NORMAL and STEADY.
 * - learner: a replica outside the group does, and ends WARMING. It applies the
 *   rest of what it copied without asking for more.
 * - restarts: a member whose store holds the log in phase TRANSFERRING or
 *   INSTALLED leaves STARTING though no message arrives. What it applied before
 *   comes again as a replay, also where that is after the end of the restart.
 *   With a full log it first applies every entry that it may, and captures that.
 *   Asked for a checkpoint it captures no less: the store has the results of
 *   all those entries, and an image holds none past its own op.
 * - successor: the RECONFIGURE into epoch 2 follows. A member that restarts in
 *   phase INSTALLED with that committed isn't NORMAL in epoch 1 any more.
 * - steady: in a STEADY epoch a restart and a catch-up apply every committed
 *   entry and store its result before the member is NORMAL (observe). */

enum { MEMBERS = 3, NODES = 4, PRIMARY = 0, LAST = 2, LEARNER = 3 };
enum { BOUNDARY = 3, CHECKED = 6, END = 8, OPS = 32 };

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint32_t watched; /* LAST or LEARNER. */
    uint64_t now;
    uint64_t client;
    bool cut;        /* No message reaches or leaves the watched replica. */
    bool unpromised; /* No EPOCH_STARTED reaches it. */
    bool unprepared; /* No PREPARE does. */
    bool unloaded; /* Its LOADs of entries past the boundary don't complete. */
    bool stalled;  /* Its APPLY of the boundary alone doesn't. */
    /* What the watched replica did since its last start. */
    uint32_t state;
    uint64_t apply; /* The last APPLY seen. */
    uint32_t applied[OPS];
    bool replayed[OPS];
    uint64_t capture; /* The last CAPTURE seen, how many, and its op. */
    uint32_t captures;
    uint64_t captured;
    uint32_t catchups;
} g;

static struct vsr_status status(uint32_t i)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(g.nodes[i]), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

/* What a crash would leave in the store of the watched replica. */
static const struct vsr_recovered *durable(void)
{
    const struct mem_store *store = mem_node_store(g.nodes[g.watched]);
    return mem_store_recovered(store, mem_store_durable(store));
}

static uint32_t phase(uint32_t i)
{
    return status(i).configuration->phase;
}

static void observe(void)
{
    if (g.nodes[g.watched] == NULL)
        return;
    const struct mem_node *node = g.nodes[g.watched];
    const struct vsr_status s = status(g.watched);
    for (size_t i = 0; i < mem_node_effects(node); i++) {
        const struct vsr_op *op = mem_node_effect(node, i);
        if (op->type == VSR_OP_APPLY && op->id != g.apply) {
            const struct vsr_apply *apply = op->data;
            g.apply = op->id;
            for (uint32_t k = 0; k < apply->batch.count; k++) {
                const uint64_t at = apply->batch.entries[k].op;
                CHECK(at < OPS);
                CHECK(at != CHECKED || s.epoch > 1 ||
                      phase(g.watched) == VSR_EPOCH_STEADY);
                g.applied[at]++;
                g.replayed[at] = apply->replay != 0;
            }
        } else if (op->type == VSR_OP_SNAPSHOT_CAPTURE && op->id != g.capture) {
            g.capture = op->id;
            g.captures++;
            g.captured = ((const struct vsr_snapshot_task *)op->data)->op;
        }
    }
    if (s.state == VSR_STATE_NORMAL && g.state != VSR_STATE_NORMAL &&
        phase(g.watched) == VSR_EPOCH_STEADY) {
        const struct mem_store *store = mem_node_store(g.nodes[g.watched]);
        CHECK(s.applied == s.committed);
        CHECK(mem_store_recovered(store, s.stored_sequence)->clients_through ==
              s.committed);
    }
    g.catchups += s.state == VSR_STATE_VIEW_CHANGE && g.state != s.state;
    g.state = s.state;
}

static bool dropped(const struct vsr_message *message, uint64_t to)
{
    const uint64_t watched = g.watched + 1;
    if (to != watched && message->from != watched)
        return false;
    return g.cut ||
           (g.unpromised && to == watched &&
            message->type == VSR_MSG_EPOCH_STARTED) ||
           (g.unprepared && to == watched && message->type == VSR_MSG_PREPARE);
}

static bool outstanding(uint32_t i, size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[i], effect);
    if (i != g.watched)
        return false;
    if (op->type == VSR_OP_APPLY)
        return g.stalled &&
               ((const struct vsr_apply *)op->data)->through == BOUNDARY;
    if (op->type == VSR_OP_LOAD) {
        const struct vsr_store_read *read = op->data;
        return g.unloaded && read->type == VSR_LOAD_LOG &&
               read->first > BOUNDARY;
    }
    return false;
}

static bool step_node(uint32_t i)
{
    struct mem_node *node = g.nodes[i];
    const struct mem_step step = mem_node_event(node, NULL);
    bool progress = step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
    CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
    if (i == g.watched)
        observe();
    for (size_t k = 0; k < mem_node_effects(node); k++) {
        if (!outstanding(i, k) && mem_node_complete(node, k, VSR_IO_OK)) {
            progress = true;
            break;
        }
    }
    if (i == g.watched)
        observe();
    return progress;
}

static bool present(uint32_t i)
{
    return g.nodes[i] != NULL && mem_node_alive(g.nodes[i]);
}

static bool turn(void)
{
    bool progress = false;
    for (uint32_t i = 0; i < NODES; i++)
        if (present(i))
            progress |= step_node(i);
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        if (dropped(mem_cluster_message(g.cluster, i, &to), to))
            mem_cluster_drop(g.cluster, i);
        else if (!mem_cluster_deliver(g.cluster, i))
            continue;
        return true;
    }
    return progress;
}

static void settle(void)
{
    for (uint32_t i = 0; i < 100000; i++)
        if (!turn())
            return;
    CHECK(false);
}

static void tick(void)
{
    g.now += 5;
    for (uint32_t i = 0; i < NODES; i++) {
        uint32_t tries = 0;
        while (present(i) && mem_node_time(g.nodes[i], g.now).consumed == 0)
            CHECK(++tries < 1000);
    }
    observe();
}

static void run(uint32_t ticks)
{
    while (ticks-- != 0) {
        tick();
        settle();
        mem_cluster_check(g.cluster);
    }
}

/* Stops as soon as it holds, with whatever is under way. */
static void until(bool (*holds)(void))
{
    while (!holds()) {
        if (!turn())
            tick();
        CHECK(g.now < 10000);
    }
}

static struct vsr_options options(uint64_t replica,
                                  const struct vsr_membership *seed,
                                  uint32_t durability)
{
    struct vsr_options result = mem_options(replica, seed);
    result.durability = durability;
    /* No election may move the primary. */
    result.view_timeout_ns = 1000000;
    return result;
}

static const struct vsr_member members[MEMBERS] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership old_group = {0, members, MEMBERS, 1};
static const struct vsr_membership new_group = {1, members, MEMBERS, 1};
static const struct vsr_membership next_group = {2, members, MEMBERS, 1};

/* Each request is the only one of its client. */
static void ask(uint32_t type, const void *body)
{
    const struct vsr_request request = {
        {{7, ++g.client}, 1}, status(PRIMARY).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, g.client, &request,
                                    1};
    CHECK(mem_node_event(g.nodes[PRIMARY], &event).consumed == 1);
    run(4);
}

static void commands(uint32_t count)
{
    const struct vsr_span span = {"handoff", 7};
    const struct vsr_blob body = {&span, 7, 1, 0};
    while (count-- != 0)
        ask(VSR_REQUEST_COMMAND, &body);
}

static void join(uint32_t durability, const struct vsr_membership *seed)
{
    struct vsr_options o = options(LEARNER + 1, seed, durability);
    o.start_mode = VSR_START_JOIN;
    o.join_role = VSR_MEMBER_FULL;
    g.nodes[LEARNER] = mem_cluster_add(g.cluster, &o);
}

static void open_group(uint32_t durability, uint32_t watched, uint32_t cache)
{
    memset(&g, 0, sizeof(g));
    g.watched = watched;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < MEMBERS; i++) {
        struct vsr_options o = options(i + 1, &old_group, durability);
        if (cache != 0) {
            o.limits.log_cache_entries = cache;
            o.limits.batch_entries = 1;
        }
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
}

/* The members but a cut one commit the log of the cases and are STEADY. */
static void history(void)
{
    const struct vsr_check_epoch check = {1};
    ask(VSR_REQUEST_RECONFIGURE, &new_group);
    run(8);
    CHECK(status(PRIMARY).epoch == 1 && phase(PRIMARY) == VSR_EPOCH_STEADY);
    CHECK(status(PRIMARY).transition_op == BOUNDARY);
    commands(2);
    ask(VSR_REQUEST_CHECK_EPOCH, &check);
    CHECK(status(PRIMARY).committed == CHECKED);
    commands(2);
    CHECK(status(PRIMARY).applied == END);
}

/* The watched replica has the state and the results of the primary. */
static void same_state(uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[g.watched]);
    const struct vsr_status s = status(g.watched);
    CHECK(phase(g.watched) == VSR_EPOCH_STEADY && s.epoch == 1);
    CHECK(s.applied == op && status(PRIMARY).applied == op);
    CHECK(mem_node_checksum(g.nodes[g.watched]) ==
          mem_node_checksum(g.nodes[PRIMARY]));
    for (uint64_t client = 1; client <= g.client; client++) {
        const struct vsr_client_record *record = mem_store_client(
            store, s.stored_sequence, (struct vsr_id){7, client});
        CHECK(record != NULL && record->op == client);
    }
}

/* Only what committed after the transfer or the restart is applied as new. */
static void ends_as_member(uint64_t end)
{
    CHECK(status(LAST).state == VSR_STATE_NORMAL);
    same_state(end);
    for (uint64_t op = BOUNDARY; op <= end; op++)
        CHECK(g.applied[op] == 1 && g.replayed[op] == (op <= END));
    commands(1);
    same_state(end + 1);
    CHECK(g.applied[end + 1] == 1 && !g.replayed[end + 1]);
    mem_cluster_destroy(g.cluster);
}

static void transfers(uint32_t durability)
{
    open_group(durability, LAST, 0);
    run(4);
    commands(2);
    g.cut = true;
    history();
    CHECK(status(LAST).epoch == 0);
    g.cut = false;
    run(40);
    ends_as_member(END);
}

/* Its seed's epoch counts as STEADY before it has copied anything. */
static bool learner_steady(void)
{
    return status(LEARNER).committed == END &&
           phase(LEARNER) == VSR_EPOCH_STEADY;
}

static void learner(uint32_t durability, bool early)
{
    open_group(durability, LEARNER, 0);
    if (early)
        join(durability, &old_group);
    run(4);
    commands(2);
    run(20);
    g.cut = true;
    history();
    if (!early)
        join(durability, &new_group);
    g.cut = false;
    until(learner_steady);
    g.cut = true;
    settle();
    CHECK(status(LEARNER).state == VSR_STATE_WARMING);
    same_state(END);
    g.cut = false;
    commands(1);
    run(8);
    CHECK(status(LEARNER).state == VSR_STATE_WARMING);
    same_state(END + 1);
    mem_cluster_destroy(g.cluster);
}

static void restart(void)
{
    mem_node_crash(g.nodes[LAST]);
    memset(g.applied, 0, sizeof(g.applied));
    memset(g.replayed, 0, sizeof(g.replayed));
    g.apply = g.capture = g.captured = 0;
    g.captures = g.catchups = 0;
    g.state = VSR_STATE_STARTING;
    CHECK(mem_node_restart(g.nodes[LAST], (struct vsr_id){900, 1}) == VSR_OK);
}

static bool stored_all(void)
{
    return durable()->hard.committed == END;
}

enum { PLAIN, FULL, HINTED };

static void restarts(bool installed, uint32_t how, uint32_t cache)
{
    uint64_t end = END;
    open_group(VSR_DURABLE, LAST, cache);
    run(4);
    commands(2);
    if (installed) {
        g.unpromised = true;
        history();
        CHECK(status(LAST).state == VSR_STATE_NORMAL);
        CHECK(status(LAST).applied == CHECKED - 1);
        CHECK(durable()->clients_through == CHECKED - 1);
    } else {
        g.cut = true;
        history();
        g.cut = false;
        until(stored_all);
    }
    CHECK(durable()->log_end == END + 1 && durable()->hard.committed == END);
    CHECK(durable()->hard.epoch->phase ==
          (installed ? VSR_EPOCH_INSTALLED : VSR_EPOCH_TRANSFERRING));
    g.cut = true;
    restart();
    const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    if (how == FULL)
        CHECK(mem_node_room(g.nodes[LAST], 0).consumed == 1);
    else if (how == HINTED)
        CHECK(mem_node_event(g.nodes[LAST], &hint).consumed == 1);
    if (cache != 0) {
        g.stalled = true;
        run(4);
        CHECK(status(LAST).state == VSR_STATE_STARTING);
        CHECK(status(LAST).applied == BOUNDARY - 1);
        g.stalled = false;
    }
    run(4);
    CHECK(status(LAST).state != VSR_STATE_STARTING);
    CHECK(status(LAST).state == VSR_STATE_NORMAL);
    CHECK(phase(LAST) == VSR_EPOCH_INSTALLED);
    CHECK(status(LAST).applied == CHECKED - 1);
    for (uint64_t op = 1; op < CHECKED; op++)
        CHECK(g.applied[op] == 1 && g.replayed[op]);
    if (how != PLAIN) {
        CHECK(g.captures == 1 && g.captured == CHECKED - 1);
        CHECK(status(LAST).checkpoint_op == CHECKED - 1);
        CHECK(mem_node_room(g.nodes[LAST], 100).consumed == 1);
    }
    g.cut = false;
    if (installed) {
        /* These commit while the CHECK_EPOCH holds the application. */
        commands(2);
        CHECK(status(LAST).applied == CHECKED - 1);
        end += 2;
        g.unpromised = false;
    }
    run(40);
    ends_as_member(end);
}

static bool stored_successor(void)
{
    return durable()->hard.committed == END + 1;
}

static void successor(void)
{
    open_group(VSR_DURABLE, LAST, 4);
    run(4);
    commands(2);
    g.unpromised = true;
    history();
    const struct vsr_request request = {
        {{7, ++g.client}, 1}, 1, VSR_REQUEST_RECONFIGURE, 0, &next_group};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, g.client, &request,
                                    1};
    CHECK(mem_node_event(g.nodes[PRIMARY], &event).consumed == 1);
    until(stored_successor);
    CHECK(durable()->hard.epoch->current->epoch == 1);
    CHECK(durable()->hard.epoch->phase == VSR_EPOCH_INSTALLED);
    g.cut = g.unloaded = true;
    restart();
    run(4);
    CHECK(status(LAST).applied >= BOUNDARY && status(LAST).epoch == 1);
    CHECK(status(LAST).state == VSR_STATE_STARTING);
    g.unloaded = false;
    run(4);
    CHECK(status(LAST).epoch == 2 && status(LAST).applied == END + 1);
    g.cut = g.unpromised = false;
    run(40);
    CHECK(status(LAST).state == VSR_STATE_NORMAL);
    CHECK(status(LAST).epoch == 2 && phase(LAST) == VSR_EPOCH_STEADY);
    CHECK(mem_node_checksum(g.nodes[LAST]) ==
          mem_node_checksum(g.nodes[PRIMARY]));
    mem_cluster_destroy(g.cluster);
}

static void steady(void)
{
    open_group(VSR_DURABLE, LAST, 0);
    run(4);
    commands(2);
    history();
    CHECK(status(LAST).state == VSR_STATE_NORMAL);
    same_state(END);
    g.cut = true;
    restart();
    run(4);
    CHECK(status(LAST).state == VSR_STATE_NORMAL);
    same_state(END);
    commands(4);
    g.cut = false;
    g.unprepared = true;
    run(20);
    CHECK(g.catchups != 0 && status(LAST).state == VSR_STATE_NORMAL);
    same_state(END + 4);
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    static const uint32_t durabilities[] = {VSR_DURABLE, VSR_REPLICATED};
    for (uint32_t i = 0; i < 2; i++) {
        transfers(durabilities[i]);
        learner(durabilities[i], false);
        learner(durabilities[i], true);
    }
    restarts(false, PLAIN, 0);
    restarts(true, PLAIN, 0);
    /* One entry at a time, so that the application stands at the boundary, once
     * the rest has been notified. */
    restarts(false, FULL, 32);
    restarts(true, FULL, 32);
    restarts(true, HINTED, 32);
    successor();
    steady();
    return 0;
}
