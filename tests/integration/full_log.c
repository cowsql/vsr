#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* A replica whose log takes no more entries takes a checkpoint by itself, in
 * whatever state it is, and goes on once that made room
 * (docs/design/decisions/full-log-takes-a-checkpoint.md). The room is either a
 * number the test reports, or that of a log in which only so many records fit
 * (mem_node_bound_log); a STORE past such a log aborts in the harness.
 *
 * - normal_work, nothing_to_capture, room_comes_first, two_at_most and
 *   pinned_memory: a primary and a backup in NORMAL.
 * - start and recovery: a member that starts with a full log.
 * - transfer and transfer_by_rounds: a catch-up with more entries than fit, and
 *   something applied to capture.
 * - partial_recovery and overtaken: one with nothing to capture, which needs a
 *   checkpoint of its source.
 * - witness_transfer: one of a witness, which has no checkpoint of its own.
 * - bounded and bounded_and_cut: whole groups that run on small logs. */

enum { NODES = 3, RETRY = 5, VIEW_TIMEOUT = 50, EFFECTS = 128 };
enum { P, N, L }; /* P leads view 0. */

/* What a member issued since its last start. */
struct issued {
    uint64_t seen[EFFECTS]; /* The operations out when it was last observed. */
    size_t seen_count;
    uint32_t stores;
    uint32_t captures;
    uint32_t publishes;
    uint32_t restores;
    uint32_t trims;
    uint32_t rounds; /* Recoveries that asked the first member. */
    uint64_t asked_at;
    uint32_t fetches;     /* Of log ranges. */
    uint64_t published;   /* The op of the last publication. */
    uint64_t appended;    /* Entries. */
    uint64_t appended_by; /* As many when it last published. */
    bool normal;          /* A NORMAL record. */
    bool normal_first;    /* That came before any publication. */
    bool answers;         /* NORMAL since the start, and the checkpoint then. */
    uint64_t answers_at;
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    struct issued issued[NODES];
    uint32_t count;
    uint32_t durability;
    uint64_t now;
    uint64_t incarnation;
    uint64_t route;
    uint32_t cut;          /* Members that no message reaches or leaves. */
    bool mute;             /* No PREPARE_OK arrives. */
    bool unheard;          /* No COMMIT reaches L. */
    bool unprepared;       /* No PREPARE does, so that L catches up. */
    bool paced;            /* No recovery asks again before RETRY. */
    uint64_t held;         /* Bit per operation type that doesn't complete. */
    uint32_t failures;     /* So many CAPTUREs of L end RETRY. */
    uint64_t makes[NODES]; /* Room reported once a TRIM or RESTORE is in. */
} g;

static uint32_t bit(uint32_t i)
{
    return UINT32_C(1) << i;
}

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static bool alive(uint32_t i)
{
    return mem_node_alive(g.nodes[i]);
}

static const struct vsr_recovered *stored(uint32_t i)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_recovered(store, mem_store_readable(store));
}

static const struct vsr_entry *entry(uint32_t i, uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_entry(store, mem_store_readable(store), op);
}

static void observe_op(uint32_t i, const struct vsr_op *op)
{
    struct issued *issued = &g.issued[i];
    if (op->type == VSR_OP_SNAPSHOT_CAPTURE) {
        issued->captures++;
    } else if (op->type == VSR_OP_SEND) {
        const struct vsr_message *message = op->data;
        issued->fetches += message->type == VSR_MSG_GET_STATE &&
                           ((const struct vsr_fetch *)message->body)->end != 0;
        if (message->type == VSR_MSG_RECOVERY && op->arg == P + 1) {
            CHECK(!g.paced || issued->rounds == 0 ||
                  g.now >= issued->asked_at + RETRY);
            issued->rounds++;
            issued->asked_at = g.now;
        }
    } else if (op->type == VSR_OP_STORE) {
        const struct vsr_store *store = op->data;
        issued->stores++;
        for (uint32_t k = 0; k < store->count; k++) {
            const struct vsr_change *change = &store->changes[k];
            if (change->type == VSR_STORE_PUBLISH_CHECKPOINT) {
                issued->publishes++;
                issued->published =
                    ((const struct vsr_checkpoint *)change->data)->op;
                issued->appended_by = issued->appended;
            }
            issued->restores += change->type == VSR_STORE_RESTORE_CHECKPOINT;
            issued->trims += change->type == VSR_STORE_TRIM;
            if (change->type == VSR_STORE_APPEND)
                issued->appended += change->count;
            if (change->type == VSR_STORE_HARD_STATE &&
                ((const struct vsr_hard_state *)change->data)->state ==
                    VSR_HARD_NORMAL &&
                !issued->normal) {
                issued->normal = true;
                issued->normal_first = issued->publishes == 0;
            }
        }
    }
}

static void observe(uint32_t i)
{
    struct issued *issued = &g.issued[i];
    const size_t count = mem_node_effects(g.nodes[i]);
    CHECK(count <= EFFECTS);
    for (size_t k = 0; k < count; k++) {
        const struct vsr_op *op = mem_node_effect(g.nodes[i], k);
        bool seen = false;
        for (size_t j = 0; j < issued->seen_count; j++)
            seen |= issued->seen[j] == op->id;
        if (!seen)
            observe_op(i, op);
    }
    for (size_t k = 0; k < count; k++)
        issued->seen[k] = mem_node_effect(g.nodes[i], k)->id;
    issued->seen_count = count;
    if (!issued->answers && status(i).state == VSR_STATE_NORMAL) {
        issued->answers = true;
        issued->answers_at = status(i).checkpoint_op;
    }
}

static void room(uint32_t i, uint64_t entries)
{
    uint32_t tries = 0;
    while (mem_node_room(g.nodes[i], entries).consumed == 0) {
        observe(i);
        CHECK(++tries < 1000);
    }
    observe(i);
}

static bool empties(const struct vsr_op *op)
{
    const struct vsr_store *store = op->data;
    if (op->type != VSR_OP_STORE)
        return false;
    for (uint32_t k = 0; k < store->count; k++)
        if (store->changes[k].type == VSR_STORE_TRIM ||
            store->changes[k].type == VSR_STORE_RESTORE_CHECKPOINT)
            return true;
    return false;
}

static bool complete(uint32_t i, size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[i], effect);
    const bool emptied = empties(op);
    int result = VSR_IO_OK;
    if ((g.held & (UINT64_C(1) << op->type)) != 0)
        return false;
    if (op->type == VSR_OP_SNAPSHOT_CAPTURE && i == L && g.failures != 0)
        result = VSR_IO_RETRY;
    if (!mem_node_complete(g.nodes[i], effect, result))
        return false;
    if (result != VSR_IO_OK)
        g.failures--;
    observe(i);
    if (emptied && g.makes[i] != 0)
        room(i, g.makes[i]);
    return true;
}

static bool dropped(const struct vsr_message *m, uint64_t to)
{
    return (g.cut & (bit((uint32_t)m->from - 1) | bit((uint32_t)to - 1))) !=
               0 ||
           (g.mute && m->type == VSR_MSG_PREPARE_OK) ||
           (g.unheard && m->type == VSR_MSG_COMMIT && to == L + 1) ||
           (g.unprepared && m->type == VSR_MSG_PREPARE && to == L + 1);
}

static bool deliver(void)
{
    for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
        uint64_t to;
        const struct vsr_message *m = mem_cluster_message(g.cluster, i, &to);
        if (dropped(m, to)) {
            mem_cluster_drop(g.cluster, i);
            return true;
        }
        if (mem_cluster_deliver(g.cluster, i)) {
            observe((uint32_t)to - 1);
            return true;
        }
    }
    return false;
}

/* Steps every member and the network until nothing is left, which also shows
 * that nobody spins. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < g.count; i++) {
            if (!alive(i))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            CHECK(s.result == VSR_OK || s.result == VSR_AGAIN);
            progress |= s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0;
            observe(i);
            for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++) {
                if (complete(i, k)) {
                    progress = true;
                    break;
                }
            }
        }
        progress |= deliver();
        if (!progress)
            return;
    }
    CHECK(false);
}

static void run(uint32_t ticks)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < g.count; i++) {
            uint32_t tries = 0;
            if (!alive(i))
                continue;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
            observe(i);
        }
        pump();
        /* It compares whole histories. */
        if (g.now % 8 == 0)
            mem_cluster_check(g.cluster);
    }
}

static void open_group(uint32_t count, uint32_t durability, bool witness,
                       uint64_t records)
{
    struct vsr_member members[NODES];
    const struct vsr_membership seed = {0, members, count, count / 2};
    memset(&g, 0, sizeof(g));
    g.count = count;
    g.durability = durability;
    g.incarnation = 900;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++)
        members[i] = (struct vsr_member){
            i + 1, witness && i == L ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL, 0};
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options options = mem_options(i + 1, &seed);
        CHECK(options.retry_ns == RETRY && options.checkpoint_interval == 0);
        CHECK(options.view_timeout_ns == VIEW_TIMEOUT);
        options.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &options);
        mem_node_bound_log(g.nodes[i], records);
    }
    run(1);
    for (uint32_t i = 0; i < count; i++)
        CHECK(status(i).state == VSR_STATE_NORMAL);
}

static void close_group(void)
{
    mem_cluster_check(g.cluster);
    mem_cluster_destroy(g.cluster);
}

/* A stop that leaves all of the store behind, synced or not, as the host's page
 * cache does when only the process ends. */
static void stop(uint32_t i)
{
    mem_node_flush(g.nodes[i]);
    mem_node_crash(g.nodes[i]);
}

static void restart(uint32_t i)
{
    g.issued[i] = (struct issued){0};
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
}

static uint64_t submit(uint32_t at, uint64_t client, uint64_t number)
{
    const struct vsr_span span = {&number, sizeof(number)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    const struct vsr_request request = {
        {{7, client}, number}, 0, VSR_REQUEST_COMMAND, 0, &body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++g.route, &request,
                                    1};
    if (mem_node_event(g.nodes[at], &event).consumed == 0)
        return 0;
    observe(at);
    return g.route;
}

static bool executed(uint32_t at, uint64_t route)
{
    for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
        uint64_t found;
        const struct vsr_reply *r = mem_node_reply(g.nodes[at], i - 1, &found);
        if (found == route)
            return r->status == VSR_REPLY_OK;
    }
    return false;
}

/* Each write is the only one of its client. */
static void submit_many(uint64_t first, uint32_t count)
{
    for (uint64_t client = first; client < first + count; client++) {
        CHECK(submit(P, client, 1) != 0);
        pump();
    }
}

static void hint(uint32_t i)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(g.nodes[i], &event).consumed == 1);
    pump();
    CHECK(status(i).checkpoint_op == status(i).applied);
}

static void took_one(uint32_t i, uint64_t op)
{
    CHECK(g.issued[i].captures == 1 && g.issued[i].publishes == 1);
    CHECK(g.issued[i].published == op && status(i).checkpoint_op == op);
    CHECK(g.issued[i].trims == 1 && stored(i)->log_begin == op + 1);
}

/* The entries that two members both retain are the same, up to the same end. */
static void same_logs(uint32_t a, uint32_t b)
{
    uint64_t op = stored(a)->log_begin > stored(b)->log_begin
                      ? stored(a)->log_begin
                      : stored(b)->log_begin;
    CHECK(stored(a)->log_end == stored(b)->log_end);
    CHECK(op < stored(a)->log_end);
    for (; op < stored(a)->log_end; op++)
        CHECK(mem_entry_equal(entry(a, op), entry(b, op)));
}

static void normal_work(uint32_t durability)
{
    uint64_t routes[3];
    open_group(NODES, durability, false, 0);
    submit_many(100, 10);
    run(12);
    room(P, 0);
    room(N, 0);
    for (uint64_t i = 0; i < 3; i++)
        routes[i] = submit(P, 200 + i, 1);
    run(3 * VIEW_TIMEOUT);
    took_one(P, 10);
    took_one(N, 10);
    CHECK(g.issued[L].captures == 0);
    CHECK(status(P).view == 0);
    for (uint32_t i = 0; i < 3; i++)
        CHECK(!executed(P, routes[i]));
    room(P, 100);
    room(N, 100);
    run(12);
    for (uint32_t i = 0; i < 3; i++)
        CHECK(executed(P, routes[i]));
    CHECK(status(N).applied == 13);
    CHECK(g.issued[P].captures == 1 && g.issued[N].captures == 1);
    /* The next time the log is full is another one. */
    room(P, 0);
    run(3);
    CHECK(g.issued[P].captures == 2 && status(P).checkpoint_op == 13);
    close_group();
}

static void nothing_to_capture(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    room(P, 0);
    run(2 * VIEW_TIMEOUT);
    CHECK(g.issued[P].captures == 0 && status(P).checkpoint_op == 0);
    room(P, 100);
    submit_many(100, 4);
    hint(P);
    CHECK(g.issued[P].captures == 1);
    room(P, 0);
    run(2 * VIEW_TIMEOUT);
    CHECK(g.issued[P].captures == 1);
    close_group();
}

/* Room that comes before the CAPTURE was issued makes it needless. */
static void room_comes_first(uint32_t durability)
{
    const struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE,
                                             VSR_READ_CAUSAL, 0};
    const struct vsr_event read = {VSR_EVENT_READ, 0, 1, &barrier, 1};
    open_group(1, durability, false, 0);
    submit_many(100, 4);
    g.held = UINT64_C(1) << VSR_OP_READ_READY;
    CHECK(mem_node_event(g.nodes[P], &read).consumed == 1);
    pump();
    room(P, 0);
    run(3);
    room(P, 5);
    run(3);
    g.held = 0;
    run(12);
    CHECK(g.issued[P].captures == 0 && status(P).checkpoint_op == 0);
    close_group();
}

/* Entries that commit one by one after the checkpoint get one more together, not
 * one each: the log keeps room for two. */
static void two_at_most(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    submit_many(100, 4);
    run(1);
    g.mute = true;
    submit_many(200, 6);
    room(P, 0);
    run(3);
    CHECK(status(P).applied == 4 && stored(P)->log_end == 11);
    took_one(P, 4);
    g.mute = false;
    for (uint64_t op = 5; op <= 10; op++) {
        const struct vsr_message ack = {
            {1, 1}, 0, 0, N + 1, VSR_MSG_PREPARE_OK, 0, op, NULL};
        const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &ack, 1};
        while (mem_cluster_messages(g.cluster) != 0)
            mem_cluster_drop(g.cluster, 0);
        CHECK(mem_node_event(g.nodes[P], &event).consumed == 1);
        g.cut = bit(N) | bit(L);
        pump();
        CHECK(status(P).applied == op);
        CHECK(g.issued[P].captures == (op == 10 ? 2 : 1));
    }
    CHECK(status(P).checkpoint_op == 10);
    close_group();
}

/* The requests that wait for room hold all the memory that input may take. The
 * capture that makes the room can't wait for them to let go of it. */
static void pinned_memory(uint32_t durability)
{
    const struct vsr_member member = {1, VSR_MEMBER_FULL, 0};
    const struct vsr_membership seed = {0, &member, 1, 0};
    struct vsr_options options = mem_options(1, &seed);
    memset(&g, 0, sizeof(g));
    g.count = 1;
    g.cluster = mem_cluster_create();
    options.durability = durability;
    options.limits.transfers = 1;
    options.limits.input_leases = 9;
    options.limits.command_bytes = 32;
    options.limits.result_bytes = 18;
    options.limits.manifest_bytes = 8;
    options.limits.message_bytes = 40;
    options.limits.pinned_payload_bytes = 154;
    g.nodes[P] = mem_cluster_add(g.cluster, &options);
    run(1);
    submit_many(100, 2);
    g.held = UINT64_C(1) << VSR_OP_SNAPSHOT_CAPTURE;
    room(P, 0);
    uint64_t last = 200;
    while (submit(P, last, 1) != 0) {
        pump();
        last++;
    }
    CHECK(last > 201);
    /* The first try fails, when the memory is gone. */
    for (size_t k = 0; k < mem_node_effects(g.nodes[P]); k++)
        if (mem_node_effect(g.nodes[P], k)->type == VSR_OP_SNAPSHOT_CAPTURE)
            CHECK(mem_node_complete(g.nodes[P], k, VSR_IO_RETRY));
    while (submit(P, last, 1) != 0) {
        pump();
        last++;
    }
    g.held = 0;
    g.makes[P] = 100;
    run(4 * RETRY);
    CHECK(status(P).checkpoint_op == 2 && status(P).applied == 2 + last - 200);
    close_group();
}

/* A member that stops with 20 ops and no checkpoint, or one at the fifth, and
 * starts with a full log. It answers as NORMAL only once a checkpoint covers
 * them. failures of its CAPTUREs end RETRY; with relieved, the host reports
 * room before they are over, and the member goes on without a checkpoint. */
static void start(uint32_t count, uint32_t durability, uint32_t failures,
                  bool earlier, bool relieved)
{
    const uint32_t i = count == 1 ? P : L;
    open_group(count, durability, false, 0);
    if (earlier) {
        submit_many(50, 5);
        run(12);
        hint(i);
        submit_many(100, 15);
    } else {
        submit_many(100, 20);
    }
    run(12);
    CHECK(status(i).applied == 20);
    stop(i);
    g.failures = failures;
    restart(i);
    room(i, 0);
    bool waited = false;
    for (uint32_t k = 0; k < 100 && status(i).state != VSR_STATE_NORMAL; k++) {
        run(1);
        if (status(i).state == VSR_STATE_NORMAL)
            break;
        waited = true;
        if (relieved && g.issued[i].captures == 2)
            room(i, 100);
    }
    const struct issued *issued = &g.issued[i];
    CHECK(status(i).state == VSR_STATE_NORMAL && status(i).applied == 20);
    if (relieved) {
        CHECK(issued->publishes == 0 && issued->captures == 2);
        g.failures = 0;
        run(4 * RETRY);
    } else {
        CHECK(g.failures == 0 && issued->captures == failures + 1);
        CHECK(issued->publishes == 1 && issued->published == 20);
        CHECK(issued->answers_at == 20);
        CHECK(!issued->normal || !issued->normal_first);
        CHECK(issued->normal == (durability == VSR_REPLICATED));
        CHECK(failures == 0 || waited);
        CHECK(status(i).checkpoint_op == 20);
        run(12);
        CHECK(issued->captures == failures + 1);
    }
    for (uint32_t k = 0; k < count; k++)
        room(k, 100);
    const uint64_t route = submit(P, 900, 1);
    run(12);
    CHECK(executed(P, route) && status(i).applied == 21);
    close_group();
}

/* A member that lost everything and whose log is full with what it recovered. */
static void recovery(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    submit_many(100, 20);
    run(12);
    mem_node_crash(g.nodes[L]);
    mem_node_lose_disk(g.nodes[L]);
    g.failures = 5;
    restart(L);
    room(L, 20);
    run(100);
    CHECK(status(L).state == VSR_STATE_NORMAL && g.failures == 0);
    CHECK(g.issued[L].appended == 20 && g.issued[L].published == 20);
    CHECK(g.issued[L].captures == 6 && g.issued[L].publishes == 1);
    CHECK(g.issued[L].normal && !g.issued[L].normal_first);
    close_group();
}

/* A backup that applied five entries, missed 30 and has room for 10. */
static void transfer(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    submit_many(100, 5);
    run(12);
    g.cut = bit(L);
    submit_many(200, 30);
    room(L, 10);
    g.makes[L] = 100;
    g.unprepared = true;
    g.cut = 0;
    run(30);
    const struct issued *issued = &g.issued[L];
    CHECK(issued->fetches != 0);
    CHECK(status(L).state == VSR_STATE_NORMAL && status(L).applied == 35);
    CHECK(issued->captures == 1 && issued->published == 5);
    CHECK(issued->appended_by == 15 && issued->appended == 35);
    CHECK(issued->restores == 0 && status(L).view == 0);
    same_logs(P, L);
    close_group();
}

/* As above, but each checkpoint makes room for five entries only. The second one
 * finds nothing applied, so the catch-up begins again, applies what it has and
 * takes the next. */
static void transfer_by_rounds(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    submit_many(100, 4);
    run(12);
    g.cut = bit(L);
    submit_many(200, 30);
    room(L, 5);
    g.makes[L] = 5;
    g.unprepared = true;
    g.cut = 0;
    run(150);
    CHECK(status(L).state == VSR_STATE_NORMAL && status(L).applied == 34);
    CHECK(g.issued[L].restores == 0 && g.issued[L].appended == 34);
    CHECK(status(L).view == 0);
    CHECK(stored(L)->log_end == stored(P)->log_end);
    close_group();
}

enum { UNCOMMITTED = 14 };

/* A recovery that filled the log before it knew anything committed. It stores no
 * more while the source has no checkpoint, and completes once it has one. With
 * offered, it finds one at the next start. */
static void partial_recovery(uint32_t durability, bool offered)
{
    open_group(NODES, durability, false, 0);
    mem_node_crash(g.nodes[L]);
    mem_node_lose_disk(g.nodes[L]);
    g.paced = g.mute = true;
    submit_many(100, UNCOMMITTED);
    CHECK(status(P).committed == 0);
    restart(L);
    room(L, 8);
    run(4 * RETRY);
    const struct issued *issued = &g.issued[L];
    CHECK(issued->appended == 8 && stored(L)->log_end == 9);
    g.mute = false;
    run(12);
    CHECK(status(P).applied == UNCOMMITTED && status(N).applied == UNCOMMITTED);
    if (offered) {
        stop(L);
        hint(P);
        restart(L);
        room(L, 0);
        g.makes[L] = 100;
        run(3);
        CHECK(issued->rounds == 1);
    } else {
        const uint32_t stores = issued->stores, rounds = issued->rounds;
        run(20 * RETRY);
        CHECK(status(L).state == VSR_STATE_RECOVERING);
        CHECK(issued->rounds >= rounds + 5 && issued->rounds <= rounds + 20);
        CHECK(issued->stores == stores && issued->captures == 0);
        hint(P);
        g.makes[L] = 100;
        run(4 * RETRY);
    }
    CHECK(status(L).state == VSR_STATE_NORMAL &&
          status(L).applied == UNCOMMITTED);
    CHECK(issued->restores == 1 && issued->captures == 0);
    const uint64_t route = submit(P, 900, 1);
    run(12);
    CHECK(executed(P, route) && status(L).applied == UNCOMMITTED + 1);
    close_group();
}

/* A catch-up whose log holds the entry that the offered checkpoint closes with.
 * It would go on from there, but nothing more fits, and it doesn't know that any
 * of it is committed. */
static void overtaken(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    g.unheard = g.mute = true;
    submit_many(100, UNCOMMITTED);
    CHECK(stored(L)->log_end == UNCOMMITTED + 1 && status(L).applied == 0);
    g.cut = bit(L);
    g.mute = false;
    run(12);
    CHECK(status(P).applied == UNCOMMITTED);
    hint(P);
    submit_many(200, 10);
    room(L, 0);
    g.makes[L] = 100;
    g.unprepared = true;
    g.cut = 0;
    g.unheard = false;
    run(4 * RETRY);
    CHECK(status(L).state == VSR_STATE_NORMAL &&
          status(L).applied == UNCOMMITTED + 10);
    CHECK(g.issued[L].restores == 1 && g.issued[L].captures == 0);
    CHECK(status(L).view == 0);
    same_logs(P, L);
    close_group();
}

/* A witness whose whole log is committed catches up without room. It can't adopt
 * the checkpoint that would free the log, since it has all that it covers, so
 * it publishes that one between two rounds. */
static void witness_transfer(uint32_t durability)
{
    open_group(NODES, durability, true, 0);
    submit_many(100, 14);
    run(12);
    CHECK(status(L).committed == 14);
    room(L, 0);
    g.cut = bit(L);
    hint(P);
    hint(N);
    submit_many(200, 10);
    g.makes[L] = 100;
    g.unprepared = true;
    g.cut = 0;
    run(8 * RETRY);
    CHECK(g.issued[L].fetches != 0);
    CHECK(status(L).state == VSR_STATE_NORMAL && status(L).committed == 24);
    CHECK(g.issued[L].publishes == 1 && g.issued[L].published == 14);
    CHECK(g.issued[L].captures == 0 && g.issued[L].restores == 0);
    CHECK(status(L).view == 0);
    same_logs(P, L);
    close_group();
}

static uint32_t leader(void)
{
    for (uint32_t i = 0; i < g.count; i++)
        if (alive(i) && status(i).state == VSR_STATE_NORMAL &&
            status(i).primary == i + 1)
            return i;
    return g.count;
}

static bool settled(void)
{
    const uint32_t at = leader();
    if (at == g.count)
        return false;
    for (uint32_t i = 0; i < g.count; i++)
        if (!alive(i) || status(i).state != VSR_STATE_NORMAL ||
            status(i).view != status(at).view ||
            status(i).committed != status(at).committed)
            return false;
    return true;
}

static void settle(void)
{
    for (uint32_t k = 0; k < 2000 && !settled(); k++)
        run(1);
    CHECK(settled());
}

/* So many requests of eight clients, each answered. */
static void serve(uint64_t *number, uint32_t count)
{
    for (uint32_t done = 0; done < count; done += 8, ++*number) {
        uint64_t routes[8];
        const uint32_t at = leader();
        CHECK(at != g.count);
        for (uint64_t client = 0; client < 8; client++) {
            routes[client] = submit(at, client, *number);
            CHECK(routes[client] != 0);
        }
        for (uint64_t client = 0; client < 8; client++) {
            uint32_t ticks = 0;
            while (!executed(at, routes[client])) {
                CHECK(++ticks < 400);
                run(1);
            }
        }
    }
}

enum { SMALL_LOG = 16 + 3 * 20 }; /* The reserve and twenty entries. */

/* A group whose logs hold about twenty entries. No start stores a record more
 * than the log takes, though nothing is written in between. All members of a
 * replicated group can't stop at once, so they take turns. */
static void bounded(uint32_t durability)
{
    uint64_t number = 1;
    open_group(NODES, durability, false, SMALL_LOG);
    CHECK(mem_node_log_room(g.nodes[P]) >= 18);
    serve(&number, 500);
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(g.issued[i].captures >= 10);
    settle();
    const uint64_t applied = status(P).applied;
    CHECK(applied >= 500);
    for (uint32_t k = 0; k < 30; k++) {
        stop(L);
        restart(L);
        settle();
        run(12);
    }
    for (uint32_t k = 0; k < 30; k++) {
        for (uint32_t i = 0; i < NODES; i++) {
            stop(i);
            if (durability == VSR_REPLICATED) {
                run(1);
                restart(i);
                settle();
            }
        }
        for (uint32_t i = 0; i < NODES; i++)
            if (!alive(i))
                restart(i);
        settle();
        run(12);
    }
    serve(&number, 40);
    settle();
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(status(i).applied >= applied + 40);
    close_group();
}

/* A member misses more than its log takes, again and again. A witness has no
 * checkpoint of its own: its log empties by those of the others, also while it
 * catches up. */
static void bounded_and_cut(uint32_t durability, bool witness)
{
    uint64_t number = 1;
    open_group(NODES, durability, witness, SMALL_LOG);
    for (uint32_t k = 0; k < 6; k++) {
        serve(&number, 24);
        settle();
        CHECK(leader() != L);
        g.cut = bit(L);
        serve(&number, 40);
        g.cut = 0;
        settle();
    }
    CHECK(stored(L)->checkpoint != NULL);
    CHECK((g.issued[L].captures == 0) == witness);
    close_group();
}

int main(void)
{
    for (uint32_t durability = 0; durability < 2; durability++) {
        normal_work(durability);
        nothing_to_capture(durability);
        room_comes_first(durability);
        two_at_most(durability);
        pinned_memory(durability);
        start(NODES, durability, 0, false, false);
        start(NODES, durability, 0, true, false);
        start(NODES, durability, 5, false, false);
        recovery(durability);
        transfer(durability);
        transfer_by_rounds(durability);
        partial_recovery(durability, false);
        partial_recovery(durability, true);
        overtaken(durability);
        witness_transfer(durability);
        bounded(durability);
        bounded_and_cut(durability, false);
        bounded_and_cut(durability, true);
    }
    start(NODES, VSR_DURABLE, 5, false, true);
    start(1, VSR_DURABLE, 0, false, false);
    start(1, VSR_DURABLE, 0, true, false);
    return 0;
}
