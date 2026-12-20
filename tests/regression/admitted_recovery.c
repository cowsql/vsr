#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A replica that a RECONFIGURE admitted can vote, lose its state and restart
 * with a seed that doesn't name it. It must not be taken for a learner that
 * never voted (docs/protocol.md "Restart and persistence": "A replica that lost
 * its state may have voted in a later group than the one it restarts with, and
 * can't know it").
 *
 * Found by reading the code: the restarted replica warmed up as a learner and
 * installed the epoch that names it from one donor, which had missed a write
 * that the replica had acknowledged. The client had been told OK, and the two
 * elected a primary without the write. No more than f members are ever without
 * their state or unreachable, and messages are only lost.
 *
 * Epoch 0 is members 1, 2 and 3. Replica 4 starts with JOIN, and epoch 1 is
 * members 1, 2 and 4.
 *
 * - write is that schedule, up to the write that took the lost one's place.
 * - member is the same schedule, and checks at every step that replica 4 isn't
 *   NORMAL while member 1, which holds the write, is away.
 * - twice restarts replica 4 once more while it warms up, after it stored that.
 *   What it owes must be in its store.
 * - replacement restarts a learner without state, lets it catch up in the old
 *   group, and replaces a dead member with it. Ordinary warm-up cannot replace
 *   quorum recovery: the learner cannot vote with one answer and after both
 *   answers it reaches STEADY without losing an acknowledged write.
 * - later unnamed admits it only in epoch 2. It must still owe recovery after
 *   following epoch 1 and restarting there. A last crash takes every effect
 *   that it runs while epoch 2 starts.
 * - faultless primary loses a primary after a proposal reaches only one backup.
 *   Learning the epoch from the other backup must not let it lead again.
 *   It reports suspected group loss in the epoch it cannot recover in.
 * - faultless prefix restarts a backup with a saved partial installation after
 *   losing its disk. The prefix extends past the boundary but is not recovery.
 *   Both it and a legacy NORMAL record with debt must recover, and report.
 * - fresh admits learners that owe nothing, as the whole next group: a donor is
 *   enough for them.
 * - settled crashes a replica as soon as the record that ends its quorum
 *   recovery is durable, and restarts it alone. It owes nothing any more.
 *
 * Each runs for every way to lose the state that applies to it. */

enum { NODES = 6 };
enum {
    P,
    N,
    O,
    L,
    X,
    Y
}; /* P leads view 0 of both epochs, N view 1 of epoch 1.
                            * L is replica 4; X and Y are learners of fresh. */
/* What the first crash takes: the unflushed state, the disk, or, of a store that
 * was flushed while the replica warmed up, all that came after. */
enum mode { REPLICATED, DISK_LOST, OUTDATED };
enum fate { DELIVER, LOSE };
enum {
    NEVER = -1,
    WHEN_NORMAL = -2
}; /* When a crash is due; or a count of effects. */

static const struct vsr_member members[NODES] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0},
    {4, VSR_MEMBER_FULL, 0}, {5, VSR_MEMBER_FULL, 0}, {6, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership seed = {0, members, 3, 1};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    enum fate link[NODES][NODES];
    enum mode mode;
    uint64_t now;
    uint64_t incarnation;
    uint64_t watched; /* L is never NORMAL in this epoch; 0 watches none. */
    uint64_t
        fenced;    /* This replica cannot vote or serve in faultless epoch 1. */
    uint32_t mute; /* Members whose answers to a RECOVERY are lost. */
    bool replacing; /* Watch epoch 1 votes and responses in replacement. */
    uint32_t recovery_answers;
    uint32_t victim; /* Crashes when due. */
    int due;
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

static bool normal(uint32_t i, uint64_t epoch)
{
    return status(i).state == VSR_STATE_NORMAL && status(i).epoch == epoch;
}

static bool steady(uint32_t i, uint32_t state, uint64_t epoch)
{
    return status(i).state == state && status(i).epoch == epoch &&
           status(i).configuration->phase == VSR_EPOCH_STEADY;
}

static void link(uint32_t a, uint32_t b, enum fate fate)
{
    g.link[a][b] = g.link[b][a] = fate;
}

static void link_all(uint32_t i, enum fate fate)
{
    for (uint32_t j = 0; j < NODES; j++)
        link(i, j, fate);
}

static bool replacement_has_quorum(void)
{
    return g.recovery_answers == (bit(P) | bit(N));
}

static bool deliver(size_t index)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(g.cluster, index, &to);
    const uint32_t from = (uint32_t)m->from - 1;
    if (m->from == g.fenced && m->epoch == 1)
        CHECK(m->type == VSR_MSG_RECOVERY || m->type == VSR_MSG_START_EPOCH ||
              m->type == VSR_MSG_NEW_EPOCH);
    if (g.replacing && !replacement_has_quorum() && from == L && m->epoch == 1)
        CHECK(m->type != VSR_MSG_PREPARE_OK &&
              m->type != VSR_MSG_EPOCH_STARTED);
    const bool answer = g.replacing && to == L + 1 && m->epoch == 1 &&
                        m->view == 0 && m->type == VSR_MSG_RECOVERY_RESPONSE;
    if (g.link[from][to - 1] == LOSE ||
        (m->type == VSR_MSG_RECOVERY_RESPONSE && (g.mute & bit(from)) != 0)) {
        mem_cluster_drop(g.cluster, index);
        return true;
    }
    if (!mem_cluster_deliver(g.cluster, index))
        return false;
    if (answer)
        g.recovery_answers |= bit(from);
    return true;
}

static const struct vsr_recovered *durable(uint32_t i)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_recovered(store, mem_store_durable(store));
}

/* The victim runs an effect, and maybe crashes before it hears of it. A message
 * changes nothing that a restart finds. */
static bool crashes(uint32_t i, size_t effect)
{
    if (i != g.victim || g.due == NEVER ||
        mem_node_effect(g.nodes[i], effect)->type == VSR_OP_SEND ||
        !mem_node_execute(g.nodes[i], effect, VSR_IO_OK))
        return false;
    if (g.due == WHEN_NORMAL) {
        const struct vsr_recovered *record = durable(i);
        if (record == NULL || record->hard.state != VSR_HARD_NORMAL)
            return false;
    } else if (g.due-- != 0)
        return false;
    g.due = NEVER;
    mem_node_crash(g.nodes[i]);
    return true;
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
            for (size_t j = 0; j < mem_node_effects(g.nodes[i]); j++) {
                if (crashes(i, j) ||
                    mem_node_complete(g.nodes[i], j, VSR_IO_OK)) {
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
        if (g.watched != 0 && alive(L))
            CHECK(!normal(L, g.watched));
        if (g.replacing && !replacement_has_quorum())
            CHECK(!normal(L, 1));
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(uint32_t i)
{
    uint32_t tries = 0;
    while (mem_node_time(g.nodes[i], g.now).consumed == 0)
        CHECK(++tries < 1000);
}

/* Time passes for some replicas only. */
static void run(uint32_t ticks, uint32_t some)
{
    for (uint32_t k = 0; k < ticks; k++) {
        g.now++;
        for (uint32_t i = 0; i < NODES; i++)
            if ((some & bit(i)) != 0 && alive(i))
                tick(i);
        pump();
    }
}

static void submit(uint32_t at, uint64_t client, uint32_t type,
                   const void *body)
{
    const struct vsr_request rq = {
        {{client, 1}, 1}, status(at).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &rq, 1};
    CHECK(mem_node_event(g.nodes[at], &event).consumed == 1);
    pump();
}

/* Each write is the only one of its client. */
static void write_text(uint32_t at, uint64_t client, const char *text)
{
    const struct vsr_span span = {text, strlen(text)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(at, client, VSR_REQUEST_COMMAND, &body);
}

/* True once the client was told OK. */
static bool answered(uint32_t at, uint64_t client)
{
    for (size_t i = 0; i < mem_node_replies(g.nodes[at]); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(g.nodes[at], i, &route);
        if (route == client && reply->status == VSR_REPLY_OK)
            return true;
    }
    return false;
}

static void check_write(uint32_t at, uint64_t client, const char *text)
{
    write_text(at, client, text);
    run(12, UINT32_MAX);
    CHECK(answered(at, client));
}

static bool holds(const struct vsr_entry *entry, const char *text)
{
    const struct vsr_span span = {text, strlen(text)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    return entry != NULL && entry->type == VSR_REQUEST_COMMAND &&
           mem_blob_equal(entry->body, &body);
}

/* The entry a replica has stored, whatever its earlier runs executed. */
static const struct vsr_entry *stored(uint32_t i, uint64_t op)
{
    const struct mem_store *store = mem_node_store(g.nodes[i]);
    return mem_store_entry(store, mem_store_readable(store), op);
}

/* The one of these that all of them are NORMAL under, or NODES. */
static uint32_t elected(uint32_t some)
{
    uint32_t primary = NODES;
    for (uint32_t i = 0; i < NODES; i++)
        if ((some & bit(i)) != 0 && status(i).state == VSR_STATE_NORMAL &&
            status(i).primary == (uint64_t)i + 1)
            primary = i;
    for (uint32_t i = 0; i < NODES && primary != NODES; i++)
        if ((some & bit(i)) != 0 && (!normal(i, status(primary).epoch) ||
                                     status(i).view != status(primary).view))
            return NODES;
    return primary;
}

static void start(enum mode mode)
{
    memset(&g, 0, sizeof(g));
    g.mode = mode;
    g.incarnation = 900;
    g.due = NEVER;
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < seed.count; i++) {
        struct vsr_options o = mem_options((uint64_t)i + 1, &seed);
        o.durability = mode == DISK_LOST ? VSR_DURABLE : VSR_REPLICATED;
        g.nodes[i] = mem_cluster_add(g.cluster, &o);
    }
    run(1, UINT32_MAX);
    check_write(P, 50, "first");
    check_write(P, 51, "second");
}

static bool warm(uint32_t i, uint64_t epoch)
{
    return steady(i, VSR_STATE_WARMING, epoch) &&
           status(i).committed == status(P).committed;
}

/* A replica that never voted starts and warms up in epoch 0. */
static void join(uint32_t i)
{
    struct vsr_options o = mem_options((uint64_t)i + 1, &seed);
    o.durability = g.mode == DISK_LOST ? VSR_DURABLE : VSR_REPLICATED;
    o.start_mode = VSR_START_JOIN;
    o.join_role = VSR_MEMBER_FULL;
    g.nodes[i] = mem_cluster_add(g.cluster, &o);
    run(30, UINT32_MAX);
    CHECK(warm(i, 0));
}

static void restart(uint32_t i)
{
    CHECK(mem_node_restart(g.nodes[i], (struct vsr_id){++g.incarnation, 1}) ==
          VSR_OK);
    run(1, bit(i));
}

static void lose_state(uint32_t i)
{
    mem_node_crash(g.nodes[i]);
    if (g.mode == DISK_LOST)
        mem_node_lose_disk(g.nodes[i]);
    CHECK((mem_store_durable(mem_node_store(g.nodes[i])) != 0) ==
          (g.mode == OUTDATED));
    restart(i);
}

/* P proposes the next epoch. */
static void reconfigure(const struct vsr_member *group, uint32_t count,
                        uint32_t faults)
{
    const struct vsr_membership next = {status(P).epoch + 1, group, count,
                                        faults};
    submit(P, 900 + next.epoch, VSR_REQUEST_RECONFIGURE, &next);
}

/* A replica crashed after it recovered from a quorum, and restarts with its disk
 * and without its peers. */
static void check_settled(uint32_t i)
{
    CHECK(durable(i)->hard.state == VSR_HARD_NORMAL);
    CHECK(durable(i)->hard.recovery_owed == 0);
    link_all(i, LOSE);
    restart(i);
    CHECK(status(i).state == VSR_STATE_NORMAL);
}

/* Epoch 1, and the last one of every schedule. */
static const struct vsr_member group[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {4, VSR_MEMBER_FULL, 0}};
static const uint32_t three = 1 << P | 1 << N | 1 << L;

static void admitted(enum mode mode, bool watch, bool again)
{
    start(mode);
    join(L);
    if (mode == OUTDATED)
        mem_node_flush(g.nodes[L]);

    /* 1. Epoch 1 starts with P, N and L. Member 3 hears nothing of it when L is
     * to warm up from it later. */
    if (again)
        link_all(O, LOSE);
    reconfigure(group, 3, 1);
    run(30, three);
    CHECK(answered(P, 901));
    for (uint32_t i = 0; i < NODES; i++)
        if ((three & bit(i)) != 0)
            CHECK(steady(i, VSR_STATE_NORMAL, 1) && status(i).view == 0);
    CHECK(status(O).state == (again ? VSR_STATE_NORMAL : VSR_STATE_RETIRED));

    /* 2. P and L hold the write, N misses it, and the client is told OK. */
    const uint64_t write = status(P).committed + 1;
    link(P, N, LOSE);
    write_text(P, 60, "PRECIOUS");
    CHECK(answered(P, 60));
    CHECK(holds(stored(P, write), "PRECIOUS"));
    CHECK(holds(stored(L, write), "PRECIOUS") && stored(N, write) == NULL);

    /* 3. P is cut off. L loses its state and warms up again. */
    link_all(P, LOSE);
    g.watched = watch ? 1 : 0;
    link(L, N, LOSE);
    if (again)
        link(L, O, DELIVER);
    lose_state(L);
    CHECK(stored(L, write) == NULL);
    run(again ? 30 : 1, bit(L));
    CHECK(status(L).state == VSR_STATE_WARMING && status(L).epoch == 0);
    if (again) {
        CHECK(status(L).committed == status(O).committed);
        mem_node_crash(g.nodes[L]);
        CHECK(mem_store_durable(mem_node_store(g.nodes[L])) != 0);
        restart(L);
        run(1, bit(L));
        CHECK(status(L).state == VSR_STATE_WARMING && status(L).epoch == 0);
    }

    /* 4. L hears of epoch 1 from N, which lacks the write. */
    link(L, N, DELIVER);
    run(40, bit(L));
    CHECK(status(L).epoch == 1);
    CHECK(stored(L, write) == NULL);
    if (watch)
        CHECK(status(L).state == VSR_STATE_RECOVERING);

    /* 5. A quorum of N and L would not have the write, and another would take
     * its place. */
    run(300, bit(N) | bit(L));
    const uint32_t primary = elected(bit(N) | bit(L));
    if (primary != NODES) {
        fprintf(stderr, "primary %u was elected without the write\n",
                primary + 1);
        check_write(primary, 61, "OTHER");
    }

    /* 6. P is back, and L recovers from it and N. */
    g.watched = 0;
    link_all(P, DELIVER);
    link_all(O, DELIVER);
    for (uint32_t k = 0; k < 1000 && elected(three) == NODES; k++)
        run(1, UINT32_MAX);
    CHECK(elected(three) != NODES);
    check_write(elected(three), 62, "after");
    for (uint32_t i = 0; i < NODES; i++) {
        if ((three & bit(i)) == 0)
            continue;
        CHECK(normal(i, 1));
        CHECK(holds(stored(i, write), "PRECIOUS"));
        CHECK(holds(mem_node_history(g.nodes[i], write), "PRECIOUS"));
        CHECK(holds(stored(i, write + 1), "after"));
    }
    if (mode == DISK_LOST) {
        mem_node_crash(g.nodes[L]);
        check_settled(L);
    }
    mem_cluster_destroy(g.cluster);
}

static void replacement(enum mode mode)
{
    start(mode);
    join(L);
    const uint64_t before = status(P).committed + 1;
    check_write(P, 60, "before replacement");
    mem_node_crash(g.nodes[O]);
    link_all(O, LOSE);
    link(L, P, LOSE);
    link(L, N, LOSE);
    lose_state(L);
    CHECK(stored(L, before) == NULL);
    /* Both surviving members answer freely during ordinary warm-up. */
    link(L, P, DELIVER);
    link(L, N, DELIVER);
    run(60, UINT32_MAX);
    CHECK(warm(L, 0));
    CHECK(holds(stored(L, before), "before replacement"));

    g.replacing = true;
    g.mute = bit(N);
    reconfigure(group, 3, 1);
    run(40, UINT32_MAX);
    CHECK(steady(P, VSR_STATE_NORMAL, 1));
    CHECK(steady(N, VSR_STATE_NORMAL, 1));
    CHECK(status(L).epoch == 1 && status(L).state == VSR_STATE_RECOVERING);
    CHECK(g.recovery_answers == bit(P));

    g.mute = 0;
    run(40, UINT32_MAX);
    CHECK(replacement_has_quorum());
    CHECK(answered(P, 901));
    CHECK(steady(L, VSR_STATE_NORMAL, 1));
    /* The next write must use L's vote: N doesn't receive it until later. */
    const uint64_t after = status(P).committed + 1;
    link(P, N, LOSE);
    check_write(P, 61, "after replacement");
    CHECK(stored(N, after) == NULL);
    link(P, N, DELIVER);
    run(40, UINT32_MAX);
    for (uint32_t i = 0; i < NODES; i++) {
        if ((three & bit(i)) == 0)
            continue;
        CHECK(steady(i, VSR_STATE_NORMAL, 1));
        CHECK(
            holds(mem_node_history(g.nodes[i], before), "before replacement"));
        CHECK(holds(mem_node_history(g.nodes[i], after), "after replacement"));
    }
    mem_cluster_destroy(g.cluster);
}

/* L loses its state in epoch 0, where it only warms up, but can't know that.
 * Epoch 1 still excludes L: it takes a donor's history and gathers promises
 * without paying its debt. Returns false once the last crash, with the disk
 * intact, would come after L has asked epoch 2 for recovery and heard from P. */
static bool later_unnamed(int crash)
{
    start(DISK_LOST);
    join(L);
    lose_state(L);
    run(30, UINT32_MAX);
    CHECK(warm(L, 0));

    reconfigure(members, 3, 1);
    run(30, UINT32_MAX);
    CHECK(warm(L, 1));
    mem_node_crash(g.nodes[L]);
    CHECK(durable(L)->hard.recovery_owed == 1);
    restart(L);
    run(30, UINT32_MAX);
    CHECK(warm(L, 1));
    check_write(P, 60, "before");

    /* N's answers to L are lost, so one member answers it, and it needs two. */
    g.watched = 2;
    g.mute = bit(N);
    g.victim = L;
    g.due = crash;
    reconfigure(group, 3, 1);
    run(40, UINT32_MAX);
    const bool crashed = g.due == NEVER;
    if (crashed) {
        restart(L);
        run(40, UINT32_MAX);
    }
    g.due = NEVER;
    CHECK(normal(P, 2) && normal(N, 2));
    CHECK(status(L).epoch == 2 && status(L).state == VSR_STATE_RECOVERING);

    g.watched = 0;
    g.mute = 0;
    run(30, UINT32_MAX);
    CHECK(steady(L, VSR_STATE_NORMAL, 2));
    check_write(P, 61, "after");
    CHECK(holds(stored(L, status(P).committed), "after"));
    mem_cluster_destroy(g.cluster);
    return crashed;
}

static void sweep_unnamed(void)
{
    int crash = 0;
    while (later_unnamed(crash))
        CHECK(++crash < 1000);
    CHECK(crash > 4);
}

static void start_faultless(enum mode mode)
{
    start(mode);
    join(L);
    reconfigure(group, 3, 0);
    run(30, UINT32_MAX);
    CHECK(answered(P, 901));
    CHECK(steady(P, VSR_STATE_NORMAL, 1));
    CHECK(steady(N, VSR_STATE_NORMAL, 1));
    CHECK(steady(L, VSR_STATE_NORMAL, 1));
    CHECK(status(O).state == VSR_STATE_RETIRED);
}

/* The seed still names epoch 0. Only N can tell P about epoch 1, and N
 * never heard its uncommitted proposal. */
static void faultless_primary(enum mode mode)
{
    start_faultless(mode);
    const uint64_t boundary = status(P).committed;
    const uint64_t pending = boundary + 1;
    link(P, N, LOSE);
    write_text(P, 60, "prepared on one backup");
    CHECK(!answered(P, 60));
    CHECK(holds(stored(L, pending), "prepared on one backup"));
    CHECK(stored(N, pending) == NULL);

    link(P, L, LOSE);
    link(P, N, DELIVER);
    g.fenced = P + 1;
    lose_state(P);
    run(40, bit(P));
    CHECK(status(P).epoch == 1 && status(P).state == VSR_STATE_RECOVERING);
    CHECK((status(P).waiting & VSR_WAITING_RECOVERIES) == 0);
    write_text(P, 61, "different command");
    link(P, L, DELIVER);
    run(40, bit(P));
    CHECK(status(P).state == VSR_STATE_RECOVERING);
    CHECK((status(P).waiting & VSR_WAITING_RECOVERIES) != 0);
    CHECK(!answered(P, 61) && stored(P, pending) == NULL);
    CHECK(status(P).committed <= boundary);
    CHECK(status(N).committed == boundary && status(L).committed == boundary);
    CHECK(holds(stored(L, pending), "prepared on one backup"));
    mem_cluster_destroy(g.cluster);
}

/* Save the valid prefix an interrupted installation could leave: the
 * boundary plus one committed command, but not the next committed command. */
static void save_partial(bool legacy_normal)
{
    const struct mem_store *donor = mem_node_store(g.nodes[P]);
    const struct vsr_recovered *record =
        mem_store_recovered(donor, mem_store_readable(donor));
    struct vsr_epoch epoch = *record->hard.epoch;
    epoch.phase = legacy_normal ? VSR_EPOCH_STEADY : VSR_EPOCH_TRANSFERRING;
    struct vsr_hard_state hard = record->hard;
    hard.epoch = &epoch;
    hard.state = legacy_normal ? VSR_HARD_NORMAL : VSR_HARD_TRANSITIONING;
    hard.recovery_owed = 1;
    hard.committed = epoch.boundary + 1;
    struct vsr_store_identity identity = record->identity;
    identity.replica = N + 1;
    struct vsr_entry prefix[4];
    CHECK(hard.committed == 4 && record->hard.committed > hard.committed);
    for (uint32_t i = 0; i < 4; i++) {
        const struct vsr_entry *entry = mem_node_history(g.nodes[P], i + 1);
        CHECK(entry != NULL);
        prefix[i] = *entry;
    }
    const struct vsr_change changes[] = {
        {VSR_STORE_IDENTITY, 1, 0, &identity},
        {VSR_STORE_APPEND, 4, 1, prefix},
        {VSR_STORE_HARD_STATE, 1, 0, &hard},
    };
    const struct vsr_store txn = {1, changes, 3, 0};
    mem_node_seed_store(g.nodes[N], &txn);
}

static void faultless_prefix(enum mode mode, bool legacy_normal)
{
    start_faultless(mode);
    check_write(P, 60, "in the prefix");
    check_write(P, 61, "after the prefix");
    const uint64_t last = status(P).committed;
    CHECK(status(N).committed == last);
    mem_node_crash(g.nodes[N]);
    mem_node_lose_disk(g.nodes[N]);
    save_partial(legacy_normal);
    CHECK(durable(N)->log_end == last && durable(N)->hard.recovery_owed == 1);

    g.fenced = N + 1;
    restart(N);
    run(40, bit(N));
    CHECK(status(N).epoch == 1 && status(N).state == VSR_STATE_RECOVERING);
    CHECK((status(N).waiting & VSR_WAITING_RECOVERIES) == 0);
    run(20, bit(N));
    CHECK(status(N).epoch == 1 && status(N).state == VSR_STATE_RECOVERING);
    CHECK((status(N).waiting & VSR_WAITING_RECOVERIES) != 0);
    CHECK(status(N).configuration->phase ==
          (legacy_normal ? VSR_EPOCH_STEADY : VSR_EPOCH_TRANSFERRING));
    CHECK(status(N).committed == last - 1 && stored(N, last) == NULL);
    CHECK(holds(mem_node_history(g.nodes[P], last), "after the prefix"));
    CHECK(holds(mem_node_history(g.nodes[L], last), "after the prefix"));
    mem_cluster_destroy(g.cluster);
}

/* Epoch 1 is replicas 4, 5 and 6. Under VSR_DURABLE two of them restarted with
 * their stores while they warmed up. No answer to a RECOVERY would arrive. */
static void fresh(enum mode mode)
{
    start(mode);
    g.mute = UINT32_MAX;
    for (uint32_t i = L; i < NODES; i++) {
        join(i);
        if (mode != DISK_LOST || i == L)
            continue;
        mem_node_crash(g.nodes[i]);
        CHECK(durable(i)->hard.state == VSR_HARD_RECOVERING);
        CHECK(durable(i)->hard.recovery_owed == 0);
        restart(i);
        run(30, UINT32_MAX);
        CHECK(warm(i, 0));
    }
    reconfigure(members + L, 3, 1);
    run(40, UINT32_MAX);
    for (uint32_t i = L; i < NODES; i++)
        CHECK(steady(i, VSR_STATE_NORMAL, 1));
    check_write(L, 60, "after");
    mem_cluster_destroy(g.cluster);
}

/* A member recovers in its own epoch, or L in the handoff into epoch 1, where
 * the epoch module stores the record. */
static void settled(uint32_t victim)
{
    start(DISK_LOST);
    if (victim == L)
        join(L);
    g.victim = victim;
    g.due = WHEN_NORMAL;
    lose_state(victim);
    if (victim == L)
        reconfigure(group, 3, 1);
    for (uint32_t k = 0; k < 100 && alive(victim); k++)
        run(1, UINT32_MAX);
    CHECK(!alive(victim));
    CHECK(durable(victim)->hard.epoch->current->epoch == (victim == L));
    check_settled(victim);
    mem_cluster_destroy(g.cluster);
}

int main(int argc, char **argv)
{
    /* With an argument, only the schedules whose name starts with it. */
    const char *only = argc > 1 ? argv[1] : "";
#define RUN(name, call)                                                        \
    do {                                                                       \
        if (strncmp(name, only, strlen(only)) == 0) {                          \
            printf("%s\n", name);                                              \
            (void)fflush(stdout);                                              \
            call;                                                              \
        }                                                                      \
    } while (0)
    RUN("write replicated", admitted(REPLICATED, false, false));
    RUN("write lost", admitted(DISK_LOST, false, false));
    RUN("member replicated", admitted(REPLICATED, true, false));
    RUN("member lost", admitted(DISK_LOST, true, false));
    RUN("member outdated", admitted(OUTDATED, true, false));
    RUN("twice lost", admitted(DISK_LOST, true, true));
    RUN("replacement replicated", replacement(REPLICATED));
    RUN("replacement durable", replacement(DISK_LOST));
    RUN("later unnamed", sweep_unnamed());
    RUN("faultless primary replicated", faultless_primary(REPLICATED));
    RUN("faultless primary durable", faultless_primary(DISK_LOST));
    RUN("faultless prefix replicated", faultless_prefix(REPLICATED, false));
    RUN("faultless prefix durable", faultless_prefix(DISK_LOST, false));
    RUN("faultless legacy normal", faultless_prefix(DISK_LOST, true));
    RUN("fresh replicated", fresh(REPLICATED));
    RUN("fresh durable", fresh(DISK_LOST));
    RUN("settled handoff", settled(L));
    RUN("settled steady", settled(N));
    return 0;
}
