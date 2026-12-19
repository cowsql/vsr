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
 * - transfer and transfer_by_steps: a catch-up with more entries than fit.
 * - kept, with_epoch, in_handoff: a recovery whose log holds the entry that the
 *   group's newer checkpoint closes with. It keeps its own checkpoint and the
 *   results
 *   (docs/design/decisions/replay-keeps-stored-results.md).
 * - partial_recovery, unheard_of and renewed: a transfer that learns from its
 *   source that what it holds is committed, applies that and captures it.
 * - blocked, blocked_recovery: one in a handoff, which can't apply all of that
 *   before it has installed the epoch.
 * - diverged: one whose log holds another entry where the checkpoint closes.
 * - witness_transfer: one of a witness, which has no checkpoint of its own.
 * - replaced and replaced_after_tail: a backup whose full log holds an entry that
 *   the next view's primary lacks
 *   (docs/design/decisions/transfer-keeps-suffix.md).
 * - start_alone: a member without room whose uncommitted tail stays in place.
 * - bounded and bounded_and_cut: whole groups that run on small logs. */

enum { NODES = 3, RETRY = 5, VIEW_TIMEOUT = 50, EFFECTS = 128, ORDER = 64 };
enum { P, N, L }; /* P leads view 0. */

/* What a member issued since its last start. */
struct issued {
    bool restarted;         /* It had a start before. */
    uint64_t seen[EFFECTS]; /* The operations out when it was last observed. */
    size_t seen_count;
    uint32_t stores;
    uint32_t captures;
    uint32_t publishes;
    uint32_t restores;
    uint32_t trims;
    uint32_t clients;   /* CLIENTS changes. */
    uint32_t installs;  /* Genesis included. */
    uint32_t snapshots; /* FETCHes of one. */
    char order[ORDER];  /* What it did, in short (did). */
    uint32_t rounds;    /* Recoveries that asked the first member. */
    uint64_t asked_at;
    uint32_t discoveries;
    uint32_t fetches;     /* Of log ranges. */
    uint64_t published;   /* The op of the last publication. */
    uint64_t replayed;    /* The last op applied as a replay. */
    uint64_t appended;    /* Entries. */
    uint64_t appended_by; /* As many when it last published. */
    bool normal;          /* A NORMAL record. */
    bool normal_first;    /* That came before any publication. */
    bool answers;         /* NORMAL since the start, and the checkpoint then. */
    uint64_t answers_at;
    uint64_t end;         /* The log's end by its STOREs, once one went out. */
    uint32_t since_entry; /* STOREs since the last that stored entries. */
    bool cut_since;       /* One of those was a TRUNCATE without entries. */
    uint32_t cuts;        /* STOREs of a TRUNCATE and a hard state alone. */
    uint32_t replaces;    /* Those with the new entries between them. */
    uint64_t cut_at;      /* The op of the last TRUNCATE. */
    uint32_t loads;       /* Of log entries. */
    uint32_t moves;       /* Moves begun (observe_move). */
    uint32_t pieces;      /* Their STOREs. */
    uint64_t piece;       /* The operation of the last one. */
    uint64_t moved;       /* Entries they named. */
    uint64_t move_first;  /* The first op of the last move... */
    uint64_t move_next;   /* ...and the op after the last piece. */
    uint32_t loaded_by;   /* Loads when the last move began. */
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
    uint32_t calling;      /* But their START_VIEW_CHANGE reach each other. */
    bool mute;             /* No PREPARE_OK arrives. */
    bool unheard;          /* No COMMIT reaches L. */
    bool unprepared;       /* No PREPARE does, so that L catches up. */
    bool unpromised;       /* No EPOCH_STARTED does. */
    bool paced;            /* No recovery asks again before RETRY. */
    uint64_t held;         /* Bit per operation type that doesn't complete. */
    uint32_t failures;     /* So many CAPTUREs of L end RETRY. */
    uint32_t capturing;    /* Members whose CAPTURE doesn't end. */
    uint64_t makes[NODES]; /* Room reported once a TRIM or RESTORE is in. */
    uint64_t says[NODES];  /* What room() reported last. */
    uint32_t batch;        /* Entries an APPEND takes. */
    uint32_t hold_piece;   /* This piece of a move, 1 the first, isn't done. */
    bool piece_held;       /* It went out. */
    bool hold_cut;         /* P's TRUNCATE without entries isn't done. */
    bool cut_held;         /* It went out. */
} g;

/* What open_group gives each member, where not zero. */
static struct {
    uint32_t batch;
    uint32_t cache;
} tune;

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

/* A member that isn't NORMAL, has no room, and lacks the next entry of a log
 * that it can fetch. */
static bool starves(uint32_t i)
{
    uint64_t entries = mem_node_log_room(g.nodes[i]);
    if (entries == UINT64_MAX)
        entries = g.says[i];
    if (entries != 0 || status(i).state == VSR_STATE_NORMAL)
        return false;
    for (uint32_t k = 0; k < g.count; k++)
        if (k != i && alive(k) && (g.cut & (bit(i) | bit(k))) == 0 &&
            stored(k)->log_end > stored(i)->log_end)
            return true;
    return false;
}

/* An APPEND of entries the log holds is a piece of a move
 * (docs/design/decisions/uncommitted-tail-moves.md): one APPEND alone, of no
 * more entries than a batch, each as the store holds it, while no other STORE
 * is out. A move begins at the first op of the log, which holds no committed
 * entry, when nothing is left to apply and at least 8 STOREs went out since the
 * last that stored entries, or a TRUNCATE without entries did, or it is the first
 * since a restart and a transfer lacks room; each further piece names the ops
 * that follow. */
static void observe_move(uint32_t i, const struct vsr_op *op,
                         const struct vsr_change *change)
{
    struct issued *issued = &g.issued[i];
    const struct vsr_store *store = op->data;
    const struct vsr_entry *entries = change->data;
    const struct vsr_status s = status(i);
    size_t out = 0;
    CHECK(store->count == 1);
    CHECK(change->count <= g.batch);
    for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++)
        out += mem_node_effect(g.nodes[i], k)->type == VSR_OP_STORE;
    CHECK(out == 1);
    for (uint32_t k = 0; k < change->count; k++)
        CHECK(mem_entry_equal(entry(i, change->first + k), &entries[k]));
    /* A move goes on at the next op: one that begins lower is another. */
    if (issued->moves == 0 || change->first < issued->move_next) {
        CHECK(issued->since_entry >= 8 || issued->cut_since ||
              (issued->restarted && issued->moves == 0 && starves(i)));
        CHECK(change->first == stored(i)->log_begin);
        CHECK(stored(i)->log_begin > s.committed);
        CHECK(s.role != VSR_MEMBER_FULL || s.applied == s.committed);
        issued->moves++;
        issued->move_first = change->first;
        issued->loaded_by = issued->loads;
    }
    issued->pieces++;
    issued->piece = op->id;
    issued->moved += change->count;
    issued->move_next = change->first + change->count;
}

/* A TRUNCATE removes no committed entry, and goes with a hard state: alone, or
 * with the entries that replace what it removes. */
static void observe_cut(uint32_t i, const struct vsr_store *store, uint32_t at)
{
    struct issued *issued = &g.issued[i];
    const uint64_t first = store->changes[at].first;
    const bool replaces = store->count == 3;
    CHECK(first > status(i).committed);
    CHECK(stored(i) == NULL || first > stored(i)->hard.committed);
    CHECK(at == 0 && (store->count == 2 || replaces));
    CHECK(store->changes[store->count - 1].type == VSR_STORE_HARD_STATE);
    CHECK(!replaces || (store->changes[1].type == VSR_STORE_APPEND &&
                        store->changes[1].first == first));
    issued->cut_at = first;
    if (replaces)
        issued->replaces++;
    else
        issued->cuts++;
}

static void observe_store(uint32_t i, const struct vsr_op *op)
{
    struct issued *issued = &g.issued[i];
    const struct vsr_store *store = op->data;
    bool entries = false;
    bool cut = false;
    if (issued->end == 0)
        issued->end = stored(i) != NULL ? stored(i)->log_end : 1;
    for (uint32_t k = 0; k < store->count; k++) {
        const struct vsr_change *change = &store->changes[k];
        if (change->type == VSR_STORE_TRUNCATE) {
            observe_cut(i, store, k);
            issued->end = change->first;
            cut = true;
        }
        if (change->type != VSR_STORE_APPEND)
            continue;
        entries = true;
        if (change->first < issued->end)
            observe_move(i, op, change);
        else
            issued->end = change->first + change->count;
    }
    issued->since_entry = entries ? 0 : issued->since_entry + 1;
    issued->cut_since = !entries && (cut || issued->cut_since);
}

/* Notes one step of a transfer, and a repeated one once. */
static void did(struct issued *issued, char step)
{
    const size_t length = strlen(issued->order);
    if (length + 1 < ORDER &&
        (length == 0 || issued->order[length - 1] != step))
        issued->order[length] = step;
}

static void observe_op(uint32_t i, const struct vsr_op *op)
{
    struct issued *issued = &g.issued[i];
    if (op->type == VSR_OP_SNAPSHOT_CAPTURE) {
        issued->captures++;
        did(issued, 'c');
    } else if (op->type == VSR_OP_SNAPSHOT_INSTALL) {
        issued->installs++;
        did(issued, 'i');
    } else if (op->type == VSR_OP_SNAPSHOT_FETCH) {
        issued->snapshots++;
    } else if (op->type == VSR_OP_APPLY) {
        const struct vsr_apply *apply = op->data;
        if (apply->replay != 0)
            issued->replayed = apply->through;
        did(issued, 'a');
    } else if (op->type == VSR_OP_SEND) {
        const struct vsr_message *message = op->data;
        issued->discoveries +=
            message->type == VSR_MSG_GET_STATE &&
            ((const struct vsr_fetch *)message->body)->end == 0;
        issued->fetches += message->type == VSR_MSG_GET_STATE &&
                           ((const struct vsr_fetch *)message->body)->end != 0;
        if (message->type == VSR_MSG_RECOVERY && op->arg == P + 1) {
            CHECK(!g.paced || issued->rounds == 0 ||
                  g.now >= issued->asked_at + RETRY);
            issued->rounds++;
            issued->asked_at = g.now;
        }
    } else if (op->type == VSR_OP_LOAD) {
        issued->loads +=
            ((const struct vsr_store_read *)op->data)->type == VSR_LOAD_LOG;
    } else if (op->type == VSR_OP_STORE) {
        const struct vsr_store *store = op->data;
        observe_store(i, op);
        issued->stores++;
        for (uint32_t k = 0; k < store->count; k++) {
            const struct vsr_change *change = &store->changes[k];
            if (change->type == VSR_STORE_PUBLISH_CHECKPOINT) {
                issued->publishes++;
                issued->published =
                    ((const struct vsr_checkpoint *)change->data)->op;
                issued->appended_by = issued->appended;
                did(issued, 'p');
            }
            if (change->type == VSR_STORE_CLIENTS) {
                issued->clients++;
                did(issued, 'r');
            }
            issued->restores += change->type == VSR_STORE_RESTORE_CHECKPOINT;
            if (change->type == VSR_STORE_TRIM) {
                issued->trims++;
                did(issued, 't');
            }
            if (change->type == VSR_STORE_APPEND) {
                issued->appended += change->count;
                did(issued, 'e');
            }
            if (change->type == VSR_STORE_HARD_STATE &&
                ((const struct vsr_hard_state *)change->data)->state ==
                    VSR_HARD_NORMAL &&
                !issued->normal) {
                did(issued, 'n');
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
    g.says[i] = entries;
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

static bool cuts(const struct vsr_op *op)
{
    const struct vsr_store *store = op->data;
    return op->type == VSR_OP_STORE && store->count == 2 &&
           store->changes[0].type == VSR_STORE_TRUNCATE;
}

static bool complete(uint32_t i, size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[i], effect);
    const bool emptied = empties(op);
    int result = VSR_IO_OK;
    if ((g.held & (UINT64_C(1) << op->type)) != 0 ||
        (op->type == VSR_OP_SNAPSHOT_CAPTURE && (g.capturing & bit(i)) != 0))
        return false;
    if (g.hold_piece != 0 && op->id == g.issued[i].piece &&
        g.issued[i].pieces == g.hold_piece) {
        g.piece_held = true;
        return false;
    }
    if (g.hold_cut && i == P && cuts(op)) {
        g.cut_held = true;
        return false;
    }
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
    const uint32_t ends = bit((uint32_t)m->from - 1) | bit((uint32_t)to - 1);
    const bool called =
        m->type == VSR_MSG_START_VIEW_CHANGE && (ends & ~g.calling) == 0;
    return ((g.cut & ends) != 0 && !called) ||
           (g.mute && m->type == VSR_MSG_PREPARE_OK) ||
           (g.unheard && m->type == VSR_MSG_COMMIT && to == L + 1) ||
           (g.unprepared && m->type == VSR_MSG_PREPARE && to == L + 1) ||
           (g.unpromised && m->type == VSR_MSG_EPOCH_STARTED && to == L + 1);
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
    for (uint32_t i = 0; i < NODES; i++)
        g.says[i] = UINT64_MAX;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < count; i++)
        members[i] = (struct vsr_member){
            i + 1, witness && i == L ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL, 0};
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options options = mem_options(i + 1, &seed);
        CHECK(options.retry_ns == RETRY && options.checkpoint_interval == 0);
        CHECK(options.view_timeout_ns == VIEW_TIMEOUT);
        options.durability = durability;
        if (tune.batch != 0)
            options.limits.batch_entries = tune.batch;
        if (tune.cache != 0)
            options.limits.log_cache_entries = tune.cache;
        g.batch = options.limits.batch_entries;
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
    g.issued[i] = (struct issued){.restarted = true};
    g.says[i] = UINT64_MAX;
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
}

static uint64_t ask(uint32_t at, uint64_t client, uint64_t number,
                    uint32_t type, const void *body)
{
    const struct vsr_request request = {
        {{7, client}, number}, status(at).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++g.route, &request,
                                    1};
    if (mem_node_event(g.nodes[at], &event).consumed == 0)
        return 0;
    observe(at);
    return g.route;
}

static uint64_t submit(uint32_t at, uint64_t client, uint64_t number)
{
    const struct vsr_span span = {&number, sizeof(number)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    return ask(at, client, number, VSR_REQUEST_COMMAND, &body);
}

/* The status the route was answered with, or UINT32_MAX. */
static uint32_t answer(uint32_t at, uint64_t route)
{
    for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
        uint64_t found;
        const struct vsr_reply *r = mem_node_reply(g.nodes[at], i - 1, &found);
        if (found == route)
            return r->status;
    }
    return UINT32_MAX;
}

static bool executed(uint32_t at, uint64_t route)
{
    return answer(at, route) == VSR_REPLY_OK;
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
    CHECK(issued->captures == 1 && issued->published == 15);
    CHECK(issued->appended_by == 15 && issued->appended == 35);
    CHECK(issued->restores == 0 && status(L).view == 0);
    same_logs(P, L);
    close_group();
}

/* As above, but each checkpoint makes room for five entries only. The catch-up
 * applies them, takes the next one and fetches on. */
static void transfer_by_steps(uint32_t durability)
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
    CHECK(g.issued[L].captures == 6 && g.issued[L].published == 34);
    CHECK(status(L).view == 0);
    CHECK(stored(L)->log_end == stored(P)->log_end);
    close_group();
}

/* L has no room for another entry, whatever it does next. */
static void fill(uint32_t i)
{
    mem_node_bound_log(g.nodes[i], mem_node_log_used(g.nodes[i]) + 18);
    CHECK(mem_node_log_room(g.nodes[i]) == 0);
}

static void ask_checkpoint(uint32_t i)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(g.nodes[i], &event).consumed == 1);
    pump();
}

static void same_state(uint32_t a, uint32_t b)
{
    CHECK(status(a).applied == status(b).applied);
    CHECK(mem_node_checksum(g.nodes[a]) == mem_node_checksum(g.nodes[b]));
}

/* A RECONFIGURE that keeps the members. */
static void next_epoch(void)
{
    const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                              {2, VSR_MEMBER_FULL, 0},
                                              {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {1, members, NODES, 1};
    CHECK(ask(P, 900, 1, VSR_REQUEST_RECONFIGURE, &next) != 0);
    run(30);
}

/* L stores 40 operations and their results, the group's checkpoint is at the
 * 20th, and L has none, or with earlier its own at the 10th, since its CAPTURES
 * fail. With epoch the 21st begins the next one. */
static void fall_short(bool earlier, bool epoch)
{
    open_group(NODES, VSR_REPLICATED, false, 0);
    submit_many(100, 10);
    run(12);
    if (earlier)
        hint(L);
    submit_many(110, 10);
    run(12);
    g.failures = UINT32_MAX;
    hint(P);
    hint(N);
    if (epoch) {
        next_epoch();
        for (uint32_t i = 0; i < NODES; i++)
            CHECK(status(i).state == VSR_STATE_NORMAL && status(i).epoch == 1);
    } else {
        submit_many(120, 1);
    }
    submit_many(200, 19);
    run(12);
    ask_checkpoint(L);
    CHECK(status(P).applied == 40 && status(P).checkpoint_op == 20);
    CHECK(stored(L)->clients_through == 40 && stored(L)->log_end == 41);
    CHECK(status(L).checkpoint_op == (earlier ? 10 : 0));
    CHECK(g.failures != UINT32_MAX);
    stop(L);
    g.failures = 0;
}

static void recover_short(bool full)
{
    if (full)
        fill(L);
    restart(L);
    run(60);
    const struct issued *issued = &g.issued[L];
    CHECK(status(L).state == VSR_STATE_NORMAL);
    CHECK(issued->restores == 0 && issued->snapshots == 0);
    same_state(P, L);
    CHECK(stored(P)->log_end == stored(L)->log_end);
    CHECK(mem_node_log_room(g.nodes[L]) != 0);
}

/* The member keeps what it has at any room, and stores no result again. With
 * full it publishes a checkpoint of its own before it is NORMAL. The group went
 * on for `more` operations meanwhile. */
static void kept(bool earlier, bool full, uint32_t more)
{
    const struct issued *issued = &g.issued[L];
    fall_short(earlier, false);
    submit_many(300, more);
    CHECK(status(P).checkpoint_op == 20);
    recover_short(full);
    CHECK(issued->appended == more && issued->captures == (full ? 1 : 0));
    if (more != 0) {
        /* Two batches are fetched before any of them is applied. */
        CHECK(strcmp(issued->order, "iacpteararn") == 0);
        CHECK(issued->published == 40 && issued->appended_by == 0);
        same_logs(P, L);
    } else {
        CHECK(issued->clients == 0);
        CHECK(strcmp(issued->order, full ? "iacptn" : "ian") == 0 ||
              strcmp(issued->order, full ? "iacpnt" : "ian") == 0);
        CHECK(status(L).checkpoint_op == (full ? 40 : earlier ? 10 : 0));
    }
    close_group();
}

/* The entry that the checkpoint closes with belongs to an earlier epoch. */
static void with_epoch(bool earlier, bool full)
{
    fall_short(earlier, true);
    recover_short(full);
    CHECK(g.issued[L].clients == 0 && status(L).applied == 40);
    close_group();
}

/* A recovery in an unfinished handoff keeps its history too, though its log
 * holds a CHECK_EPOCH that it can't apply yet. The member stops with the epoch
 * INSTALLED or, while its first APPLY is out, TRANSFERRING. */
static void in_handoff(bool installed)
{
    const struct vsr_check_epoch check = {1};
    open_group(NODES, VSR_REPLICATED, false, 0);
    submit_many(100, 4);
    run(12);
    g.unpromised = installed;
    g.cut = installed ? 0 : bit(L);
    next_epoch();
    CHECK(ask(P, 901, 1, VSR_REQUEST_CHECK_EPOCH, &check) != 0);
    submit_many(200, 4);
    run(12);
    g.held = installed ? 0 : UINT64_C(1) << VSR_OP_APPLY;
    g.cut = 0;
    run(30);
    CHECK(status(L).state ==
          (installed ? VSR_STATE_NORMAL : VSR_STATE_TRANSITIONING));
    CHECK(stored(L)->log_end == 11 && stored(L)->hard.committed == 10);
    CHECK(stored(L)->hard.epoch->phase ==
          (installed ? VSR_EPOCH_INSTALLED : VSR_EPOCH_TRANSFERRING));
    CHECK(stored(L)->clients_through == (installed ? 5 : 4));
    stop(L);
    g.held = 0;
    hint(P);
    hint(N);
    CHECK(status(P).checkpoint_op == 10);
    restart(L);
    run(60);
    const struct issued *issued = &g.issued[L];
    CHECK(status(L).state == VSR_STATE_NORMAL && status(L).epoch == 1);
    CHECK(issued->restores == 0 && issued->snapshots == 0);
    CHECK(status(L).checkpoint_op == 0);
    if (installed) {
        CHECK(status(L).applied == 5 && issued->clients == 0);
        g.unpromised = false;
        run(30);
    }
    CHECK(status(L).configuration->phase == VSR_EPOCH_STEADY);
    same_state(P, L);
    close_group();
}

enum { UNCOMMITTED = 14, HELD = 8 };

/* A recovery that filled the log before it knew anything committed. It stores
 * and captures nothing while the source doesn't know either. Once the source
 * has committed the entries, the member applies those it holds, though nobody
 * asks for a checkpoint. With offered the source takes one meanwhile. The log
 * of the member ends before it, so that is restored. */
static void partial_recovery(uint32_t durability, bool offered)
{
    open_group(NODES, durability, false, 0);
    mem_node_crash(g.nodes[L]);
    mem_node_lose_disk(g.nodes[L]);
    g.paced = g.mute = true;
    submit_many(100, UNCOMMITTED);
    CHECK(status(P).committed == 0);
    restart(L);
    room(L, HELD);
    run(4 * RETRY);
    const struct issued *issued = &g.issued[L];
    CHECK(issued->appended == HELD && stored(L)->log_end == HELD + 1);
    const uint32_t stores = issued->stores, rounds = issued->rounds;
    run(20 * RETRY);
    CHECK(status(L).state == VSR_STATE_RECOVERING && status(L).applied == 0);
    CHECK(issued->rounds >= rounds + 5 && issued->rounds <= rounds + 20);
    CHECK(issued->stores == stores && issued->captures == 0);
    CHECK(status(P).committed == 0);
    g.makes[L] = 100;
    if (offered) {
        stop(L);
        g.mute = false;
        run(12);
        hint(P);
        restart(L);
        room(L, 0);
        run(3);
        CHECK(issued->rounds == 1);
        CHECK(issued->restores == 1 && issued->snapshots == 1);
        CHECK(issued->captures == 0);
    } else {
        g.mute = false;
        run(6 * RETRY);
        CHECK(status(P).checkpoint_op == 0);
        CHECK(issued->restores == 0 && issued->captures == 1);
        CHECK(issued->published == HELD && issued->appended_by == HELD);
        CHECK(issued->appended == UNCOMMITTED);
    }
    CHECK(status(L).state == VSR_STATE_NORMAL);
    CHECK(status(L).applied == UNCOMMITTED);
    same_state(P, L);
    const uint64_t route = submit(P, 900, 1);
    run(12);
    CHECK(executed(P, route) && status(L).applied == UNCOMMITTED + 1);
    close_group();
}

/* A catch-up that has never heard that the entries in its full log are
 * committed. The source has room and, unless hinted, no checkpoint. */
static void unheard_of(uint32_t durability, bool hinted)
{
    open_group(NODES, durability, false, 0);
    g.unheard = g.mute = true;
    submit_many(100, UNCOMMITTED);
    CHECK(stored(L)->log_end == UNCOMMITTED + 1 && status(L).applied == 0);
    g.cut = bit(L);
    g.mute = false;
    run(12);
    CHECK(status(P).applied == UNCOMMITTED);
    if (hinted)
        hint(P);
    submit_many(200, 10);
    room(L, 0);
    g.makes[L] = 100;
    g.unprepared = true;
    g.cut = 0;
    g.unheard = false;
    run(4 * RETRY);
    const struct issued *issued = &g.issued[L];
    CHECK(status(L).state == VSR_STATE_NORMAL && status(L).view == 0);
    CHECK(issued->restores == 0 && issued->captures == 1);
    CHECK(issued->published == UNCOMMITTED &&
          issued->appended_by == UNCOMMITTED);
    CHECK(issued->appended == UNCOMMITTED + 10);
    CHECK(status(P).checkpoint_op == (hinted ? UNCOMMITTED : 0));
    same_state(P, L);
    same_logs(P, L);
    close_group();
}

/* The source lets go of its offer after the member has applied what it holds,
 * while the CAPTURE is out, and the host finds room without it. The next round
 * goes on from the application as it is. In a handoff there is none: what the
 * member holds passes the boundary, so it installs that. The sources, which it
 * asked for a checkpoint too, never end theirs. */
static void renewed(uint32_t durability, bool handoff)
{
    open_group(NODES, durability, false, 0);
    g.capturing = bit(P) | bit(N);
    if (handoff) {
        submit_many(50, 4);
        run(12);
        g.cut = bit(L);
        next_epoch();
        submit_many(100, UNCOMMITTED);
        room(L, 4);
        g.cut = 0;
    } else {
        mem_node_crash(g.nodes[L]);
        mem_node_lose_disk(g.nodes[L]);
        submit_many(100, UNCOMMITTED);
        restart(L);
        room(L, HELD);
    }
    g.held = UINT64_C(1) << VSR_OP_SNAPSHOT_CAPTURE;
    run(250);
    struct issued *issued = &g.issued[L];
    CHECK(issued->captures == 1 && status(L).applied == HELD);
    CHECK(status(L).state ==
          (handoff ? VSR_STATE_TRANSITIONING : VSR_STATE_RECOVERING));
    CHECK(issued->installs == (handoff ? 2 : 1));
    issued->installs = 0;
    const uint32_t discoveries = issued->discoveries, rounds = issued->rounds;
    room(L, 100);
    g.failures = 1;
    g.held = 0;
    run(6 * RETRY);
    CHECK(g.failures == 0);
    if (handoff)
        CHECK(issued->discoveries == discoveries && issued->rounds == rounds);
    else
        CHECK(issued->discoveries + issued->rounds > discoveries + rounds);
    CHECK(status(L).state == VSR_STATE_NORMAL && issued->normal_first);
    CHECK(issued->installs == 0 && issued->restores == 0);
    same_state(P, L);
    CHECK(stored(P)->log_end == stored(L)->log_end);
    close_group();
}

/* L learns of an epoch that the others have installed, and its log fills with a
 * CHECK_EPOCH of that epoch, which it can't apply before its own handoff ends. It
 * applies and captures the two entries past the boundary that it may, gives the
 * donor up, installs what it holds, and applies the CHECK_EPOCH then. If it has
 * lost its state it may not do that: it asks again until a source has a
 * checkpoint past the entry. The sources take one for its request and end it
 * last. */
static void blocked(uint32_t durability, bool lost)
{
    const struct vsr_check_epoch check = {1};
    tune.batch = 1; /* The application stands at the boundary once. */
    open_group(NODES, durability, false, 0);
    tune.batch = 0;
    g.capturing = bit(P) | bit(N);
    submit_many(100, 4);
    run(12);
    g.cut = bit(L);
    next_epoch();
    submit_many(150, 2);
    CHECK(ask(P, 901, 1, VSR_REQUEST_CHECK_EPOCH, &check) != 0);
    submit_many(200, 10);
    run(12);
    CHECK(status(P).applied == 18 && status(L).applied == 4);
    if (lost) {
        mem_node_crash(g.nodes[L]);
        mem_node_lose_disk(g.nodes[L]);
        restart(L);
    }
    room(L, lost ? 8 : 4);
    g.cut = 0;
    run(20 * RETRY);
    const struct issued *issued = &g.issued[L];
    CHECK(status(L).epoch == 1);
    if (!lost) {
        CHECK(status(L).state == VSR_STATE_NORMAL && status(L).view == 0);
        CHECK(stored(L)->log_end == 9 && issued->appended == 8);
        CHECK(issued->captures == 2 && issued->published == 8);
        CHECK(issued->discoveries == 1);
        room(L, 100);
        run(10 * RETRY);
        CHECK(status(L).applied == 18 && issued->restores == 0);
        /* The transfer ended with eight entries known to be committed. */
        CHECK(issued->replayed == 8);
        same_state(P, L);
        close_group();
        return;
    }
    CHECK(status(L).state == VSR_STATE_RECOVERING && status(L).applied == 7);
    CHECK(stored(L)->log_end == 9 && issued->appended == 8);
    CHECK(issued->captures == 1 && issued->published == 7);
    const uint32_t stores = issued->stores, rounds = issued->rounds;
    run(20 * RETRY);
    CHECK(issued->stores == stores && issued->rounds >= rounds + 5);
    g.makes[L] = 100;
    CHECK(issued->restores == 0 && g.issued[P].captures == 1);
    g.capturing = 0;
    run(10 * RETRY);
    CHECK(status(L).state == VSR_STATE_NORMAL && issued->restores == 1);
    same_state(P, L);
    close_group();
}

/* A recovery that stops before such an entry, with an epoch INSTALLED and the log
 * full with that entry and the next two. The group's checkpoint closes with the
 * last of them. The member keeps its own at first, and takes the group's when
 * that got it nowhere, though nobody takes a newer one. */
static void blocked_recovery(void)
{
    const struct vsr_check_epoch check = {1};
    open_group(NODES, VSR_REPLICATED, false, 0);
    submit_many(100, 4);
    run(12);
    g.unpromised = true;
    next_epoch();
    submit_many(150, 2);
    CHECK(ask(P, 901, 1, VSR_REQUEST_CHECK_EPOCH, &check) != 0);
    submit_many(200, 2);
    run(12);
    CHECK(status(L).applied == 7 && stored(L)->log_end == 11);
    hint(L);
    stop(L);
    hint(P);
    hint(N);
    submit_many(300, 8);
    run(12);
    CHECK(status(P).applied == 18 && status(P).checkpoint_op == 10);
    g.unpromised = false;
    restart(L);
    room(L, 0);
    g.makes[L] = 100;
    run(20 * RETRY);
    CHECK(status(L).state == VSR_STATE_NORMAL);
    CHECK(status(P).checkpoint_op == 10 && g.issued[L].restores == 1);
    run(12);
    CHECK(status(L).configuration->phase == VSR_EPOCH_STEADY);
    same_state(P, L);
    close_group();
}

/* L leads, and proposes entries that nobody else gets. The others commit their
 * own in the next view and checkpoint them. */
static void diverged(uint32_t durability)
{
    open_group(NODES, durability, false, 0);
    submit_many(100, 4);
    run(12);
    g.cut = bit(P);
    run(3 * VIEW_TIMEOUT);
    CHECK(status(N).state == VSR_STATE_NORMAL && status(N).primary == N + 1);
    g.cut = 0;
    run(60);
    g.cut = bit(N);
    run(3 * VIEW_TIMEOUT);
    CHECK(status(L).state == VSR_STATE_NORMAL && status(L).primary == L + 1);
    g.cut = bit(L);
    for (uint64_t client = 200; client < 206; client++)
        CHECK(submit(L, client, 1) != 0);
    pump();
    const uint64_t end = stored(L)->log_end;
    CHECK(end >= 11);
    stop(L);
    run(3 * VIEW_TIMEOUT);
    CHECK(status(P).state == VSR_STATE_NORMAL && status(P).primary == P + 1);
    submit_many(300, 4);
    run(12);
    const uint64_t op = status(P).applied;
    CHECK(op < end);
    hint(P);
    hint(N);
    submit_many(310, 8);
    run(12);
    CHECK(!mem_entry_equal(entry(L, op), mem_node_history(g.nodes[P], op)));
    g.cut = 0;
    restart(L);
    run(60);
    CHECK(status(L).state == VSR_STATE_NORMAL);
    CHECK(g.issued[L].restores == 1 && g.issued[L].snapshots == 1);
    CHECK(status(L).checkpoint_op == op);
    same_state(P, L);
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

/* So many requests of eight clients, each answered. A client asks again when
 * it is told BUSY, as a primary whose commitment waits for a quorum tells it
 * (decisions/stuck-disk-stands-aside). */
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
                if (answer(at, routes[client]) == VSR_REPLY_BUSY) {
                    routes[client] = submit(at, client, *number);
                    CHECK(routes[client] != 0);
                }
                CHECK(++ticks < 400);
                run(1);
            }
        }
    }
}

/* The reserve and twenty entries, each with its own record, a copy, its
 * commitment and its result. */
enum { SMALL_LOG = 16 + 4 * 20 };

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

/* A backup misses more than its log takes, again and again. A witness has no
 * checkpoint of its own: its log empties by those of the others, also while it
 * catches up. The member cut off may start views meanwhile, and lead after;
 * then the other backup is cut off next. */
static void bounded_and_cut(uint32_t durability, bool witness)
{
    uint64_t number = 1;
    open_group(NODES, durability, witness, SMALL_LOG);
    for (uint32_t k = 0; k < 6; k++) {
        serve(&number, 24);
        settle();
        const uint32_t away = leader() != L ? L : N;
        CHECK(!witness || away == L);
        g.cut = bit(away);
        serve(&number, 40);
        g.cut = 0;
        settle();
    }
    CHECK(stored(L)->checkpoint != NULL);
    CHECK((g.issued[L].captures == 0) == witness);
    close_group();
}

/* The entries [first, end) of two members are the same. */
static void same_entries(uint32_t a, uint32_t b, uint64_t first, uint64_t end)
{
    for (uint64_t op = first; op < end; op++)
        CHECK(mem_entry_equal(entry(a, op), entry(b, op)));
}

/* Two members, the third away, hold checkpoint 71 and the uncommitted entries
 * from 72, P five of them and B four, and B has no room for the fifth
 * (docs/design/decisions/uncommitted-tail-moves.md). Cut off from P, B hears
 * the calls of the member away, and the two go from view to view, a record
 * each, with no view won. B stores its four again in two pieces of two, the
 * first loaded since its cache holds two entries; one that waits across a view
 * change is followed by the next ops. Once B has
 * room again it takes the fifth entry and all five commit. Later, with room
 * and an entry nobody commits, B moves nothing. With `crash`, B restarts while piece `crash` waits to be
 * written: from before the first piece, between them, and after the last,
 * once a second move begins; it recovers all four entries. */
static void tail_block(uint32_t durability, bool witness, uint32_t crash)
{
    const uint32_t B = witness ? L : N;
    const uint32_t away = witness ? N : L;
    tune.batch = 2;
    tune.cache = 2;
    open_group(NODES, durability, witness, 0);
    tune.batch = tune.cache = 0;
    submit_many(100, 71);
    run(12);
    hint(P);
    hint(N);
    run(12);
    CHECK(stored(P)->log_begin == 72 && stored(B)->log_begin == 72);
    g.cut = bit(away);
    g.mute = true;
    room(B, 4);
    submit_many(200, 5);
    run(3);
    CHECK(stored(P)->log_end == 77 && stored(B)->log_end == 76);
    CHECK(status(P).committed == 71 && g.issued[B].moves == 0);
    const uint32_t loads = g.issued[B].loads;
    /* B leaves view after view, a record each: it hears only the calls of the
     * member away, so a quorum calls for each view but none can win one
     * (decisions/view-called-by-quorum). */
    g.cut = bit(away) | bit(P);
    g.calling = bit(away) | bit(B);
    g.hold_piece = crash != 0 ? crash : 1;
    for (uint32_t k = 0; k < 40 * VIEW_TIMEOUT && !g.piece_held; k++)
        run(1);
    CHECK(g.piece_held && g.issued[B].move_first == 72);
    CHECK(g.issued[B].loaded_by > loads);
    if (crash != 0) {
        stop(B);
        g.hold_piece = 0;
        g.piece_held = false;
        restart(B);
        CHECK(stored(B)->log_begin == 72 && stored(B)->log_end == 76);
        same_entries(P, B, 72, 76);
        room(B, 0);
    } else {
        const uint64_t view = status(B).view;
        while (status(B).view == view)
            run(1);
        g.hold_piece = 0;
        g.piece_held = false;
    }
    for (uint32_t k = 0; k < 40 * VIEW_TIMEOUT && g.issued[B].moved < 4; k++)
        run(1);
    CHECK(g.issued[B].moves == 1 && g.issued[B].pieces == 2);
    CHECK(g.issued[B].move_next == 76);
    same_entries(P, B, 72, 76);
    /* Together again, they wait for B, which lacks entry 76. */
    g.cut = bit(away);
    g.calling = 0;
    g.mute = false;
    run(4 * VIEW_TIMEOUT);
    CHECK(status(P).committed == 71 && status(B).committed == 71);
    CHECK(status(B).state != VSR_STATE_NORMAL ||
          status(B).view != status(P).view);
    CHECK(g.issued[P].moves == 0);
    room(B, 2);
    for (uint32_t k = 0;
         k < 40 * VIEW_TIMEOUT &&
         !(status(B).state == VSR_STATE_NORMAL && status(P).committed == 76 &&
           status(B).committed == 76);
         k++)
        run(1);
    CHECK(status(B).state == VSR_STATE_NORMAL);
    CHECK(status(P).committed == 76 && status(B).committed == 76);
    CHECK(stored(B)->log_end >= 77);
    same_entries(P, B, 72, 77);
    /* With room, B moves nothing, view after view. A witness keeps entries that
     * others checkpointed (open/store-short-witness-waits). */
    if (witness) {
        close_group();
        return;
    }
    hint(P);
    hint(N);
    CHECK(stored(B)->log_begin == 77);
    room(B, 100);
    g.mute = true;
    submit_many(300, 1);
    g.cut = bit(away) | bit(P);
    g.calling = bit(away) | bit(B);
    const uint32_t stores = g.issued[B].stores, pieces = g.issued[B].pieces;
    run(12 * VIEW_TIMEOUT);
    CHECK(g.issued[B].stores >= stores + 8 && g.issued[B].pieces == pieces);
    close_group();
}

/* P, which led view 0, holds `tail` entries that N has too and then one that
 * nobody else has, none committed. N leads view 1 and proposes another entry at
 * that op, and L, which voted for it, is away. Nothing reaches P yet. Returns the
 * op of the entry that P must replace. */
static uint64_t stale_tail(uint32_t durability, uint32_t tail)
{
    open_group(NODES, durability, false, 0);
    submit_many(100, 71);
    run(12);
    for (uint32_t i = 0; i < NODES; i++)
        hint(i);
    run(12);
    g.mute = true;
    submit_many(200, tail);
    run(3);
    g.cut = bit(P);
    CHECK(submit(P, 300, 1) != 0);
    pump();
    for (uint32_t k = 0;
         k < 8 * VIEW_TIMEOUT && leader() != N &&
         !(status(N).state == VSR_STATE_NORMAL && status(N).primary == N + 1);
         k++)
        run(1);
    g.cut = bit(P) | bit(L);
    CHECK(status(N).state == VSR_STATE_NORMAL && status(N).primary == N + 1);
    CHECK(submit(N, 400, 1) != 0);
    pump();
    const uint64_t op = 72 + tail;
    CHECK(stored(P)->log_begin == 72 && stored(P)->log_end == op + 1);
    CHECK(stored(N)->log_end == op + 1);
    CHECK(!mem_entry_equal(entry(P, op), entry(N, op)));
    CHECK(status(P).committed == 71 && status(N).committed == 71);
    return op;
}

static void told(uint32_t i, uint64_t entries)
{
    if (mem_node_log_room(g.nodes[i]) == UINT64_MAX)
        room(i, entries);
}

/* P took N's entry, and the group goes on. */
static void goes_on(uint64_t op)
{
    uint64_t number = 1;
    for (uint32_t k = 0;
         k < 40 * VIEW_TIMEOUT &&
         !(status(P).state == VSR_STATE_NORMAL && status(P).committed >= op);
         k++)
        run(1);
    CHECK(status(P).state == VSR_STATE_NORMAL && status(P).committed >= op);
    CHECK(leader() != g.count);
    CHECK(mem_entry_equal(mem_node_history(g.nodes[P], op),
                          mem_node_history(g.nodes[N], op)));
    told(P, UINT64_MAX);
    for (uint32_t k = 0; k < 4; k++)
        serve(&number, 8);
    CHECK(status(leader()).committed >= op + 32);
    for (uint32_t k = 0; k < 8 * VIEW_TIMEOUT && status(P).committed < op + 32;
         k++)
        run(1);
    CHECK(status(P).committed >= op + 32);
}

/* P stops and starts again. A start under VSR_REPLICATED needs both others. */
static void restart_stale(uint32_t durability)
{
    stop(P);
    g.hold_cut = g.cut_held = false;
    if (durability == VSR_REPLICATED)
        g.cut = 0;
    restart(P);
    told(P, 0);
}

/* The stale entry is all that P's log holds above its commitment. With room for
 * one more, one STORE replaces it. Else one TRUNCATE removes it, and P stores
 * nothing more of the transfer until the host reports room. With `crash` 1, P
 * stops before that STORE is written, and with 2 after it. */
static void replaced(uint32_t durability, uint64_t entries, uint32_t crash)
{
    const struct issued *issued = &g.issued[P];
    const uint64_t op = stale_tail(durability, 0);
    const uint64_t appended = issued->appended;
    room(P, entries);
    g.hold_cut = crash == 1;
    g.mute = false;
    g.cut = bit(L);
    if (entries != 0) {
        goes_on(op);
        CHECK(issued->replaces == 1 && issued->cuts == 0);
        CHECK(issued->cut_at == op);
        close_group();
        return;
    }
    run(20 * RETRY);
    CHECK(g.cut_held == (crash == 1));
    CHECK(issued->cuts == 1 && issued->cut_at == op);
    CHECK(issued->replaces == 0 && issued->appended == appended);
    CHECK(stored(P)->log_end == (crash == 1 ? op + 1 : op));
    if (crash != 0) {
        restart_stale(durability);
        run(20 * RETRY);
        CHECK(issued->cuts == (crash == 1 ? 1 : 0));
        CHECK(issued->replaces == 0 && issued->appended == 0);
        CHECK(stored(P)->log_end == op);
    }
    CHECK(status(P).state != VSR_STATE_NORMAL && status(P).committed == 71);
    CHECK(issued->moves == 0);
    const uint32_t cut = issued->cuts;
    room(P, 1);
    goes_on(op);
    CHECK(issued->cuts == cut && issued->replaces == 0);
    close_group();
}

/* P's log holds three more uncommitted entries, which N has too, and takes no
 * more than four. They stay, and once the TRUNCATE is in they move at once, in
 * two pieces, though fewer than 8 STOREs went out: only that gives P room. A
 * host that reports none even then sees no second move. With `crash`, P stops
 * while piece `crash` waits to be written. Started again it lacks room for N's
 * entry, so the whole tail moves once more. The next move needs 8 STOREs, which
 * a recovery under VSR_REPLICATED doesn't come to. */
static void replaced_after_tail(uint32_t durability, bool bounded,
                                uint32_t crash)
{
    const struct issued *issued = &g.issued[P];
    const bool again = crash != 0 && !bounded && durability == VSR_DURABLE;
    tune.batch = 2;
    const uint64_t op = stale_tail(durability, 3);
    tune.batch = 0;
    if (bounded) {
        mem_node_flush(g.nodes[P]);
        mem_node_bound_log(g.nodes[P], 16 + 4 * 4);
    }
    told(P, 0);
    g.hold_piece = crash != 0 ? crash : 1;
    g.mute = false;
    g.cut = bit(L);
    for (uint32_t k = 0; k < 20 * RETRY && !g.piece_held; k++)
        run(1);
    CHECK(g.piece_held && issued->since_entry == 0);
    CHECK(issued->cuts == 1 && issued->cut_at == op);
    CHECK(issued->replaces == 0 && issued->moves == 1);
    CHECK(issued->move_first == 72 && stored(P)->log_end == op);
    if (bounded)
        CHECK(mem_node_log_room(g.nodes[P]) == 0);
    g.hold_piece = 0;
    if (crash != 0) {
        /* L may have to be back for that, and nobody commits the tail before P
         * has N's entry: P would apply it and take a checkpoint instead. */
        g.mute = true;
        restart_stale(durability);
    }
    if (!bounded) {
        run(20 * RETRY);
        CHECK(issued->moves == 1 && issued->pieces == 2);
        CHECK(issued->move_next == op && stored(P)->log_end == op);
        CHECK(status(P).state != VSR_STATE_NORMAL);
        same_entries(P, N, 72, op);
        if (again) {
            /* P hears only L's calls, and stores a view after the other. */
            const uint32_t cut = g.cut;
            g.cut = bit(N) | bit(L);
            g.calling = bit(P) | bit(L);
            for (uint32_t k = 0; k < 40 * VIEW_TIMEOUT && issued->moves == 1;
                 k++)
                run(1);
            CHECK(issued->moves == 2 && issued->move_first == 72);
            g.cut = cut;
            g.calling = 0;
        }
        room(P, 1);
    }
    if (crash != 0) {
        for (uint32_t k = 0;
             k < 40 * VIEW_TIMEOUT && status(P).state != VSR_STATE_NORMAL; k++)
            run(1);
        CHECK(status(P).state == VSR_STATE_NORMAL);
        CHECK(status(P).committed == 71 && stored(P)->log_end == op + 1);
        CHECK(issued->moves == (again ? 2 : 1) && issued->captures == 0);
        g.mute = false;
        g.cut = bit(L);
    }
    goes_on(op);
    if (crash == 0)
        CHECK(issued->cuts == 1 && issued->replaces == 0);
    close_group();
}

/* N holds three uncommitted entries that the others have too, and no room. It
 * starts again and again, first cut off, so without a transfer, and then with the
 * one that makes it NORMAL, which brings nothing N lacks. A start alone moves
 * nothing (docs/design/decisions/uncommitted-tail-moves.md). */
static void start_alone(uint32_t durability)
{
    const struct issued *issued = &g.issued[N];
    open_group(NODES, durability, false, 0);
    submit_many(100, 71);
    run(12);
    for (uint32_t i = 0; i < NODES; i++)
        hint(i);
    run(12);
    g.mute = true;
    submit_many(200, 3);
    run(3);
    CHECK(stored(N)->log_begin == 72 && stored(N)->log_end == 75);
    for (uint32_t k = 0; k < 20; k++) {
        const bool transfers = k >= 10;
        g.cut = transfers ? 0 : bit(N);
        stop(N);
        restart(N);
        room(N, 0);
        run(3 * VIEW_TIMEOUT);
        CHECK((status(N).state == VSR_STATE_NORMAL) == transfers);
        CHECK(issued->moves == 0 && issued->stores < 8);
        CHECK(status(N).committed == 71 && stored(N)->log_end == 75);
    }
    same_entries(P, N, 72, 75);
    room(N, UINT64_MAX);
    g.mute = false;
    run(4 * VIEW_TIMEOUT);
    CHECK(status(N).committed >= 74);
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
        transfer_by_steps(durability);
        partial_recovery(durability, false);
        partial_recovery(durability, true);
        unheard_of(durability, false);
        unheard_of(durability, true);
        renewed(durability, false);
        renewed(durability, true);
        blocked(durability, false);
        blocked(durability, true);
        diverged(durability);
        witness_transfer(durability);
        bounded(durability);
        bounded_and_cut(durability, false);
        bounded_and_cut(durability, true);
        tail_block(durability, false, 0);
        tail_block(durability, true, 0);
        replaced(durability, 1, 0);
        replaced(durability, 0, 0);
        replaced(durability, 0, 1);
        replaced(durability, 0, 2);
        for (uint32_t crash = 0; crash <= 2; crash++) {
            replaced_after_tail(durability, false, crash);
            replaced_after_tail(durability, true, crash);
        }
        start_alone(durability);
    }
    for (uint32_t crash = 1; crash <= 3; crash++)
        tail_block(VSR_DURABLE, false, crash);
    for (uint32_t way = 0; way < 4; way++) {
        kept((way & 1) != 0, (way & 2) != 0, 0);
        with_epoch((way & 1) != 0, (way & 2) != 0);
    }
    in_handoff(false);
    in_handoff(true);
    blocked_recovery();
    kept(false, true, 10);
    kept(true, true, 10);
    start(NODES, VSR_DURABLE, 5, false, true);
    start(1, VSR_DURABLE, 0, false, false);
    start(1, VSR_DURABLE, 0, true, false);
    return 0;
}
