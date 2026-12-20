#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* A start, or a recovery that keeps failing, stores next to nothing when nothing
 * changed, so it can't fill the log between two checkpoints.
 *
 * Found with the store's log: a member stored every client record since its
 * checkpoint again at each start, and one whose donor refused its fetches stored
 * a RECOVERING record for each refusal, at the speed of the refusals.
 *
 * - refused has a member that is behind the group's checkpoint ask for it while
 *   every FETCH fails, or the SNAPSHOT_SYNC of what each one brought ends RETRY,
 *   in each way to be behind: a recovery, a catch-up, a warm-up and the
 *   installation of an epoch. It asks again after retry_ns, not before, and
 *   stores nothing meanwhile.
 * - elected has a primary elect fail in the same way. The next view is another
 *   member's turn, and starts at once.
 * - interrupted has a recovery store its NORMAL record and meet a later epoch
 *   before it is NORMAL. The RECOVERING fence keeps that record's cleared debt.
 *   A durable restart asks for a later descriptor; a replicated restart still
 *   asks a quorum.
 * - caught_up_twice has a member catch up, become NORMAL and catch up again,
 *   with nothing committed in between. The second fence says what the first one
 *   did, but the NORMAL record is the last one, so it is stored again.
 * - restarted starts a member again and again with nothing new in the log: no
 *   start stores a result or the published checkpoint again, and how much it
 *   stores doesn't depend on the log. The results are still there for a query
 *   and for a retried request.
 * - recovered_again stops a recovery just before its NORMAL record. The next
 *   one selects the checkpoint that is published already, and installs it
 *   without restoring the store to it.
 * - partly restarts a member that had stored the results of its log in part. The
 *   batch that the stored ones end in is stored whole, and nothing before it.
 *
 * Each runs in both durability modes. */

enum { NODES = 4, RETRY = 5, FAILURES = 20, EFFECTS = 128 };
enum { P, N, L, J }; /* P leads view 0, N view 1 and L view 2; J joins. */

static const struct vsr_member members[NODES] = {{1, VSR_MEMBER_FULL, 0},
                                                 {2, VSR_MEMBER_FULL, 0},
                                                 {3, VSR_MEMBER_FULL, 0},
                                                 {4, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership seed = {0, members, 3, 1};

/* What a member issued since its last start. */
struct issued {
    uint64_t seen[EFFECTS]; /* The operations out when it was last observed. */
    size_t seen_count;
    uint32_t stores;
    uint32_t clients;
    uint32_t restores;
    uint32_t installs;   /* Of a checkpoint. */
    uint32_t recoveries; /* RECOVERY messages, and GET_STATE too in asked. */
    uint32_t asked;
    uint64_t first_result;
    uint64_t elect_at; /* The last START_VIEW_CHANGE, and its view. */
    uint64_t elect_view;
    uint32_t hard;   /* The state of the last hard state. */
    uint32_t fences; /* STOREs of a VIEW_CHANGE and nothing else. */
    bool fell_back;  /* It said RECOVERING, and the one before it NORMAL. */
};

/* What the host refuses of an adoption, and how. */
struct refusal {
    uint32_t type;
    int status;
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    struct issued issued[NODES];
    uint32_t durability;
    uint64_t now;
    uint64_t incarnation;
    uint32_t cut;    /* Members that no message reaches or leaves. */
    uint32_t victim; /* Its refusal.type ends so, unless that is OK. */
    struct refusal refusal;
    uint32_t refused; /* How many did, the last one when. */
    uint64_t refused_at;
    bool unheard;   /* No PREPARE reaches L. */
    bool mute;      /* No PREPARE_OK of L arrives. */
    uint32_t held;  /* The operation type that doesn't complete at L. */
    uint32_t state; /* Of a STORE, only with a hard state in this state. */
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
    return g.nodes[i] != NULL && mem_node_alive(g.nodes[i]);
}

static const struct vsr_hard_state *hard_of(const struct vsr_op *op)
{
    const struct vsr_store *store = op->data;
    if (op->type != VSR_OP_STORE)
        return NULL;
    for (uint32_t i = 0; i < store->count; i++)
        if (store->changes[i].type == VSR_STORE_HARD_STATE)
            return store->changes[i].data;
    return NULL;
}

static void observe_op(uint32_t i, const struct vsr_op *op)
{
    struct issued *issued = &g.issued[i];
    if (op->type == VSR_OP_STORE) {
        const struct vsr_store *store = op->data;
        issued->stores++;
        for (uint32_t k = 0; k < store->count; k++) {
            const struct vsr_change *change = &store->changes[k];
            if (change->type == VSR_STORE_RESTORE_CHECKPOINT)
                issued->restores++;
            if (change->type == VSR_STORE_HARD_STATE) {
                issued->fell_back = issued->hard == VSR_HARD_NORMAL &&
                                    hard_of(op)->state == VSR_HARD_RECOVERING;
                issued->hard = hard_of(op)->state;
                issued->fences +=
                    issued->hard == VSR_HARD_VIEW_CHANGE && store->count == 1;
            }
            if (change->type == VSR_STORE_CLIENTS) {
                const struct vsr_client_record *records = change->data;
                if (issued->clients++ == 0)
                    issued->first_result = records[0].op;
            }
        }
    } else if (op->type == VSR_OP_SNAPSHOT_INSTALL) {
        if (((const struct vsr_snapshot_task *)op->data)->checkpoint != NULL)
            issued->installs++;
    } else if (op->type == VSR_OP_SEND) {
        const struct vsr_message *message = op->data;
        if (message->type == VSR_MSG_START_VIEW_CHANGE) {
            issued->elect_at = g.now;
            issued->elect_view = message->view;
        }
        if (message->type == VSR_MSG_RECOVERY ||
            message->type == VSR_MSG_GET_STATE) {
            issued->recoveries += message->type == VSR_MSG_RECOVERY;
            issued->asked++;
            if (i == g.victim && g.refused != 0)
                CHECK(g.now >= g.refused_at + RETRY);
        }
    }
}

static bool seen(const struct issued *issued, uint64_t id)
{
    for (size_t k = 0; k < issued->seen_count; k++)
        if (issued->seen[k] == id)
            return true;
    return false;
}

static void observe(uint32_t i)
{
    struct issued *issued = &g.issued[i];
    const size_t count = mem_node_effects(g.nodes[i]);
    CHECK(count <= EFFECTS);
    for (size_t k = 0; k < count; k++)
        if (!seen(issued, mem_node_effect(g.nodes[i], k)->id))
            observe_op(i, mem_node_effect(g.nodes[i], k));
    for (size_t k = 0; k < count; k++)
        issued->seen[k] = mem_node_effect(g.nodes[i], k)->id;
    issued->seen_count = count;
}

static bool held(uint32_t i, const struct vsr_op *op)
{
    if (i != L || g.held == 0 || op->type != g.held)
        return false;
    return g.held != VSR_OP_STORE ||
           (hard_of(op) != NULL && hard_of(op)->state == g.state);
}

static bool complete(uint32_t i, size_t effect)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[i], effect);
    if (held(i, op))
        return false;
    if (op->type != g.refusal.type || i != g.victim ||
        g.refusal.status == VSR_IO_OK)
        return mem_node_complete(g.nodes[i], effect, VSR_IO_OK);
    if (!mem_node_complete(g.nodes[i], effect, g.refusal.status))
        return false;
    g.refused++;
    g.refused_at = g.now;
    return true;
}

static bool deliver(size_t index)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(g.cluster, index, &to);
    if ((g.cut & (bit((uint32_t)m->from - 1) | bit((uint32_t)to - 1))) != 0) {
        mem_cluster_drop(g.cluster, index);
        return true;
    }
    if ((g.unheard && m->type == VSR_MSG_PREPARE && to == L + 1) ||
        (g.mute && m->type == VSR_MSG_PREPARE_OK && m->from == L + 1)) {
        mem_cluster_drop(g.cluster, index);
        return true;
    }
    return mem_cluster_deliver(g.cluster, index);
}

/* Steps every member and the network until nothing is left. */
static void pump(void)
{
    for (size_t turn = 0; turn < 200000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            if (!alive(i))
                continue;
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
                progress = true;
            observe(i);
            for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++) {
                if (complete(i, k)) {
                    progress = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < mem_cluster_messages(g.cluster); i++) {
            if (deliver(i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(g.cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

/* Time passes for some members only. */
static void run(uint32_t ticks, uint32_t some)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++) {
            uint32_t tries = 0;
            if ((some & bit(i)) == 0 || !alive(i))
                continue;
            while (mem_node_time(g.nodes[i], g.now).consumed == 0)
                CHECK(++tries < 1000);
        }
        pump();
    }
}

static void add(uint32_t i, uint32_t start_mode)
{
    struct vsr_options options = mem_options((uint64_t)i + 1, &seed);
    options.durability = g.durability;
    options.start_mode = start_mode;
    if (start_mode == VSR_START_JOIN)
        options.join_role = VSR_MEMBER_FULL;
    g.nodes[i] = mem_cluster_add(g.cluster, &options);
}

static void start(uint32_t durability)
{
    memset(&g, 0, sizeof(g));
    g.durability = durability;
    g.incarnation = 900;
    g.victim = NODES;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < seed.count; i++)
        add(i, VSR_START_NEW);
    run(1, UINT32_MAX);
}

static void restart(uint32_t i)
{
    g.issued[i] = (struct issued){0};
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
}

/* A stop that leaves all of the store behind, synced or not, as the host's page
 * cache does when only the process ends. */
static void stop(uint32_t i)
{
    mem_node_flush(g.nodes[i]);
    mem_node_crash(g.nodes[i]);
}

static bool settled(uint32_t i, uint32_t state)
{
    return status(i).state == state && status(i).epoch == status(P).epoch &&
           status(i).configuration->phase == VSR_EPOCH_STEADY &&
           status(i).applied == status(P).applied;
}

static void submit(uint32_t at, uint64_t client, uint32_t type,
                   const void *body)
{
    const struct vsr_request request = {
        {{client, 1}, 1}, status(at).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &request, 1};
    CHECK(mem_node_event(g.nodes[at], &event).consumed == 1);
    pump();
}

static void command(uint32_t at, uint64_t client)
{
    const struct vsr_span span = {&client, sizeof(client)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(at, client, VSR_REQUEST_COMMAND, &body);
}

/* The last reply to a client, NULL without one. */
static const struct vsr_reply *reply(uint32_t at, uint64_t client)
{
    for (size_t i = mem_node_replies(g.nodes[at]); i > 0; i--) {
        uint64_t route;
        const struct vsr_reply *r = mem_node_reply(g.nodes[at], i - 1, &route);
        if (route == client)
            return r;
    }
    return NULL;
}

/* Each write is the only one of its client. */
static void write_ops(uint64_t first, uint32_t count)
{
    for (uint64_t client = first; client < first + count; client++) {
        command(P, client);
        CHECK(reply(P, client) != NULL &&
              reply(P, client)->status == VSR_REPLY_OK);
    }
    run(12, ~g.cut);
}

static void checkpoint(uint32_t some)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    for (uint32_t i = 0; i < NODES; i++)
        if ((some & bit(i)) != 0)
            CHECK(mem_node_event(g.nodes[i], &event).consumed == 1);
    run(12, some);
    for (uint32_t i = 0; i < NODES; i++)
        if ((some & bit(i)) != 0)
            CHECK(status(i).checkpoint_op == status(i).applied);
}

/* A member whose view or epoch went on without it. */
enum behind { RECOVERY, CATCH_UP, WARM_UP, INSTALLATION, WAYS };

static uint32_t fall_behind(enum behind way)
{
    const uint32_t others = bit(P) | bit(N);
    if (way == RECOVERY) {
        mem_node_crash(g.nodes[L]);
        if (g.durability == VSR_DURABLE)
            mem_node_lose_disk(g.nodes[L]);
    }
    g.cut = bit(L);
    write_ops(100, 12);
    if (way == INSTALLATION) {
        const struct vsr_membership next = {1, members, 3, 1};
        submit(P, 200, VSR_REQUEST_RECONFIGURE, &next);
        run(30, others);
        CHECK(status(P).epoch == 1 && status(N).epoch == 1);
        write_ops(300, 4);
    }
    checkpoint(others);
    if (way == WARM_UP) {
        add(J, VSR_START_JOIN);
        return J;
    }
    if (way == RECOVERY)
        restart(L);
    return L;
}

static void refused(uint32_t durability, enum behind way,
                    struct refusal refusal)
{
    static const uint32_t states[WAYS] = {
        VSR_STATE_RECOVERING, VSR_STATE_VIEW_CHANGE, VSR_STATE_WARMING,
        VSR_STATE_TRANSITIONING};
    start(durability);
    write_ops(50, 4);
    const uint32_t late = fall_behind(way);
    const struct issued *issued = &g.issued[late];
    g.victim = late;
    g.refusal = refusal;
    if (way != WARM_UP)
        g.cut = 0;

    for (uint32_t k = 0; k < 200 && g.refused == 0; k++)
        run(1, UINT32_MAX);
    CHECK(g.refused == 1);
    CHECK(status(late).state == states[way]);
    const uint32_t stores = issued->stores;
    const uint32_t asked = issued->asked;
    if (way == RECOVERY)
        CHECK(stores == 1 && issued->hard == VSR_HARD_RECOVERING);
    for (uint32_t k = 0; k < 40 * RETRY && g.refused < FAILURES; k++)
        run(1, UINT32_MAX);
    CHECK(g.refused == FAILURES);
    CHECK(issued->asked >= asked + FAILURES - 1);
    CHECK(issued->stores == stores);
    CHECK(status(late).state == states[way]);

    g.refusal.status = VSR_IO_OK;
    run(60, UINT32_MAX);
    CHECK(settled(late, way == WARM_UP ? VSR_STATE_WARMING : VSR_STATE_NORMAL));
    CHECK(mem_node_checksum(g.nodes[late]) == mem_node_checksum(g.nodes[P]));
    mem_cluster_destroy(g.cluster);
}

/* N is behind the checkpoint and is elected without P. */
static void elected(uint32_t durability, struct refusal refusal)
{
    start(durability);
    write_ops(50, 4);
    g.cut = bit(N);
    write_ops(100, 12);
    checkpoint(bit(P) | bit(L));
    mem_node_crash(g.nodes[P]);
    g.cut = 0;
    g.victim = N;
    g.refusal = refusal;
    for (uint32_t k = 0; k < 400 && g.refused == 0; k++)
        run(1, UINT32_MAX);
    CHECK(g.refused != 0 && g.refused_at == g.now);
    CHECK(g.issued[N].elect_view == 2 && g.issued[N].elect_at == g.now);

    g.refusal.status = VSR_IO_OK;
    run(200, UINT32_MAX);
    for (uint32_t i = N; i <= L; i++)
        CHECK(status(i).state == VSR_STATE_NORMAL &&
              status(i).applied == status(L).applied);
    CHECK(status(L).primary == status(N).primary);
    mem_cluster_destroy(g.cluster);
}

static void lose_state(uint32_t i)
{
    mem_node_crash(g.nodes[i]);
    if (g.durability == VSR_DURABLE)
        mem_node_lose_disk(g.nodes[i]);
    restart(i);
}

/* The hard state that a restart finds if all that was stored is kept. */
static const struct vsr_hard_state *recorded(uint32_t i)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return &mem_store_recovered(store, mem_store_readable(store))->hard;
}

static void interrupted(uint32_t durability)
{
    start(durability);
    write_ops(50, 4);
    lose_state(L);
    g.held = VSR_OP_STORE;
    g.state = VSR_HARD_NORMAL;
    run(30, UINT32_MAX);
    CHECK(status(L).state == VSR_STATE_RECOVERING);
    CHECK(g.issued[L].hard == VSR_HARD_NORMAL);

    const struct vsr_membership next = {1, members, 3, 1};
    submit(P, 200, VSR_REQUEST_RECONFIGURE, &next);
    run(30, bit(P) | bit(N));
    CHECK(status(P).epoch == 1 && status(N).epoch == 1);
    CHECK(status(L).state == VSR_STATE_RECOVERING && status(L).epoch == 0);

    /* The NORMAL record is stored, and nothing after it yet. */
    g.state = VSR_HARD_RECOVERING;
    pump();
    CHECK(g.issued[L].fell_back);
    CHECK(recorded(L)->state == VSR_HARD_NORMAL);
    g.held = 0;
    for (uint32_t turn = 0; recorded(L)->state == VSR_HARD_NORMAL; turn++) {
        CHECK(turn < 100);
        for (size_t k = 0; k < mem_node_effects(g.nodes[L]); k++)
            if (mem_node_execute(g.nodes[L], k, VSR_IO_OK))
                break;
    }
    CHECK(recorded(L)->state == VSR_HARD_RECOVERING);
    CHECK(recorded(L)->epoch->current->epoch == 0);
    CHECK(recorded(L)->recovery_owed == 0);
    stop(L);

    g.cut = bit(L);
    restart(L);
    run(30, UINT32_MAX);
    CHECK(status(L).state == VSR_STATE_RECOVERING && status(L).epoch == 0);
    if (durability == VSR_DURABLE) {
        CHECK(g.issued[L].asked != 0 && g.issued[L].recoveries == 0);
        CHECK(g.issued[L].stores == 0);
    } else
        CHECK(g.issued[L].recoveries != 0);
    g.cut = 0;
    run(60, UINT32_MAX);
    CHECK(status(L).epoch == 1 && settled(L, VSR_STATE_NORMAL));
    mem_cluster_destroy(g.cluster);
}

static void caught_up_twice(uint32_t durability)
{
    start(durability);
    write_ops(50, 4);
    /* P commits nothing without a vote of L. */
    g.cut = bit(N);
    g.mute = true;
    g.issued[L] = (struct issued){0};
    for (uint32_t k = 1; k <= 2; k++) {
        g.unheard = true;
        command(P, 100 + 2 * k);
        g.unheard = false;
        command(P, 101 + 2 * k);
        CHECK(g.issued[L].fences == k);
        CHECK(g.issued[L].hard == VSR_HARD_NORMAL);
        CHECK(status(L).state == VSR_STATE_NORMAL && status(L).committed == 4);
        CHECK(status(L).view == 0);
    }
    g.cut = 0;
    g.mute = false;
    run(30, UINT32_MAX);
    CHECK(status(P).committed == 8 && settled(L, VSR_STATE_NORMAL));
    mem_cluster_destroy(g.cluster);
}

/* A recovery is stopped once it has everything but its NORMAL record. The next
 * one selects the checkpoint that it published. */
static void recovered_again(uint32_t durability)
{
    start(durability);
    write_ops(50, 8);
    checkpoint(bit(P) | bit(N) | bit(L));
    write_ops(100, 12);
    lose_state(L);
    g.held = VSR_OP_STORE;
    g.state = VSR_HARD_NORMAL;
    run(30, UINT32_MAX);
    CHECK(g.issued[L].hard == VSR_HARD_NORMAL && g.issued[L].restores == 1);
    for (uint32_t k = 0; k < 3; k++) {
        stop(L);
        restart(L);
        run(30, UINT32_MAX);
        CHECK(status(L).state == VSR_STATE_RECOVERING);
        CHECK(status(L).checkpoint_op == 8);
        CHECK(status(L).applied == status(P).applied);
        CHECK(g.issued[L].recoveries != 0 && g.issued[L].installs != 0);
        CHECK(g.issued[L].restores == 0 && g.issued[L].clients == 0);
        CHECK(g.issued[L].stores == 1);
    }
    g.held = 0;
    run(30, UINT32_MAX);
    CHECK(settled(L, VSR_STATE_NORMAL));
    CHECK(mem_node_checksum(g.nodes[L]) == mem_node_checksum(g.nodes[P]));
    mem_cluster_destroy(g.cluster);
}

/* What every client asks of the new primary L, and what P told it. */
static void check_results(uint64_t first, uint32_t count)
{
    for (uint64_t client = first; client < first + count; client++) {
        const struct vsr_id id = {client, 1};
        const struct vsr_event query = {VSR_EVENT_CLIENT_QUERY, 0, client, &id,
                                        1};
        const struct vsr_reply *told = reply(P, client);
        CHECK(told != NULL && told->status == VSR_REPLY_OK);
        CHECK(mem_node_event(g.nodes[L], &query).consumed == 1);
        pump();
        const struct vsr_reply *known = reply(L, client);
        CHECK(known != NULL && known->status == VSR_REPLY_CLIENT_STATE);
        CHECK((known->flags & VSR_REPLY_EXECUTED) != 0);
        CHECK(known->request.number == 1 && known->op == told->op);
        CHECK(known->result.code == told->result.code);
        command(L, client);
        known = reply(L, client);
        CHECK(known->status == VSR_REPLY_OK && known->op == told->op);
        CHECK(known->result.code == told->result.code);
    }
}

/* Starts L ten times, its log holding `tail` operations since the checkpoint.
 * Returns what a start stored. */
static uint32_t restarted(uint32_t durability, uint32_t tail)
{
    uint32_t stores = 0;
    start(durability);
    write_ops(50, 8);
    checkpoint(bit(P) | bit(N) | bit(L));
    write_ops(100, tail);
    CHECK(settled(L, VSR_STATE_NORMAL));
    for (uint32_t k = 0; k < 10; k++) {
        const uint32_t before = stores;
        stop(L);
        restart(L);
        run(30, UINT32_MAX);
        CHECK(settled(L, VSR_STATE_NORMAL));
        stores = g.issued[L].stores;
        /* The first one can take the primary's checkpoint for its own. */
        CHECK(k == 0 ||
              (g.issued[L].clients == 0 && g.issued[L].restores == 0));
        CHECK(k < 2 || stores == before);
    }

    /* L leads once N and then P are gone. */
    const uint64_t last = status(P).applied;
    CHECK(last == 8 + tail);
    mem_node_flush(g.nodes[P]);
    g.cut = bit(P);
    run(150, bit(N) | bit(L));
    CHECK(status(N).primary == 2 && settled(N, VSR_STATE_NORMAL));
    g.cut = 0;
    run(60, UINT32_MAX);
    CHECK(status(P).primary == 2 && settled(L, VSR_STATE_NORMAL));
    g.cut = bit(N);
    run(150, bit(P) | bit(L));
    CHECK(status(L).primary == 3 && settled(L, VSR_STATE_NORMAL));
    check_results(50, 8);
    check_results(100, tail);
    CHECK(status(L).applied == last);
    mem_cluster_destroy(g.cluster);
    return stores;
}

/* L applies the last of 20 operations, but no result from 13 on is stored. */
static void partly(uint32_t durability)
{
    start(durability);
    write_ops(50, 12);
    g.held = VSR_OP_APPLY;
    write_ops(100, 8);
    CHECK(status(L).applied == 12 && status(L).committed == 20);
    stop(L);
    g.held = 0;
    restart(L);
    run(30, UINT32_MAX);
    CHECK(settled(L, VSR_STATE_NORMAL));
    CHECK(g.issued[L].clients == 2 && g.issued[L].first_result == 9);
    for (uint64_t client = 100; client < 108; client++) {
        const struct mem_store *store = mem_node_store(g.nodes[L]);
        const struct vsr_client_record *record = mem_store_client(
            store, mem_store_readable(store), (struct vsr_id){client, 1});
        CHECK(record != NULL && record->op == 13 + client - 100);
    }
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    static const uint32_t modes[] = {VSR_DURABLE, VSR_REPLICATED};
    static const struct refusal refusals[] = {
        {VSR_OP_SNAPSHOT_FETCH, VSR_IO_RETRY},
        {VSR_OP_SNAPSHOT_FETCH, VSR_IO_FAILED},
        {VSR_OP_SNAPSHOT_SYNC, VSR_IO_RETRY}};
    for (uint32_t i = 0; i < 2; i++) {
        for (uint32_t k = 0; k < 3; k++) {
            for (int way = 0; way < WAYS; way++)
                refused(modes[i], (enum behind)way, refusals[k]);
            elected(modes[i], refusals[k]);
        }
        partly(modes[i]);
        caught_up_twice(modes[i]);
        recovered_again(modes[i]);
        CHECK(restarted(modes[i], 0) == restarted(modes[i], 40));
        interrupted(modes[i]);
    }
    return 0;
}
