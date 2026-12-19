/* fork, pipe, dup2 and waitpid under -std=c11. */
#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Oracle H10's comparison of the applied positions (docs/design/harnesses.md).
 *
 * Found by the seeded scheduler, which runs an effect and completes it in
 * separate actions: a SNAPSHOT_INSTALL that has run leaves the application
 * behind what its replica still reports, until the replica learns of it.
 *
 * Member L misses the RECONFIGURE that begins epoch 1, so it installs the epoch
 * from scratch: no member has a checkpoint, and the install takes L's
 * application from LAST back to 0.
 *
 * - install_takes_back runs the install, checks, completes it and checks again.
 * - Every other test has a core report an applied position that its host's
 *   application never reached, by completing an APPLY that never ran, and
 *   expects the refusal: in normal work, while an install is outstanding that
 *   hasn't run or has failed, on one member while another's install has run,
 *   and after an install that completed or that a crash ended.
 *
 * A refusal aborts, so a child process runs the check.
 *
 * And a crash that keeps a part of what a node hadn't flushed
 * (mem_node_crash_keep), as a power cut leaves it under VSR_REPLICATED, which
 * never syncs. L notes what its store says at each revision as that becomes
 * readable, and the records that each STORE takes.
 *
 * - crash_keeps crashes L at its durable revision, between that and its
 *   readable one, and there, checks the store against the notes, and has L
 *   recover from the two others and end with their history. A RECLAIM has
 *   passed the revision, or the log is bounded, where a RECLAIM would sync: so
 *   none runs, and the notes say what the log must count.
 * - kept_before_a_drop has the revision name a checkpoint that L has dropped
 *   since, for a later one: a crash brings the snapshot back with it.
 * - keep_refused expects the refusal of a revision outside the range, and of
 *   one that a RECLAIM freed on a node that wasn't told to keep it.
 *
 * Two isolated durable replicas replay hand-built stores (H9 and H10).
 * Their histories may diverge after S across restart numbers, but never
 * through S, nor at any op within the same number. A discarded request can
 * also execute at a new op and with a different result. */

enum { NODES = 3, LAST = 4 };
enum { P, N, L }; /* P leads view 0 of both epochs. */
enum { NOTES = 64, BOUND = 100 };

/* What L's store said at one revision, and what its STORE took of the log. */
struct note {
    uint64_t log_end;
    uint64_t committed;
    uint64_t view;
    uint64_t last_normal_view;
    uint64_t clients_through;
    uint64_t checkpoint_op; /* 0: it names none. */
    uint64_t records;
    uint32_t state;
    uint32_t clients; /* How many of the test's have a record. */
};

static struct {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint64_t client; /* The last one that sent its only request. */
    bool cut;        /* No message reaches or leaves L. */
    uint32_t
        held[NODES]; /* Operations of this type don't complete; 0: all do. */
    bool noting;
    bool dropped;             /* L ran a SNAPSHOT_DROP while noting. */
    struct note notes[NOTES]; /* By revision. */
    uint64_t noted;           /* The last one. */
} g;

static const struct vsr_member members[NODES] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0}};

static struct vsr_status status(uint32_t i)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(g.nodes[i]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static size_t find(uint32_t i, uint32_t type)
{
    for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++)
        if (mem_node_effect(g.nodes[i], k)->type == type)
            return k;
    return SIZE_MAX;
}

static bool deliver(size_t index)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(g.cluster, index, &to);
    if (g.cut && (to == L + 1 || m->from == L + 1)) {
        mem_cluster_drop(g.cluster, index);
        return true;
    }
    return mem_cluster_deliver(g.cluster, index);
}

static struct note look(uint64_t sequence)
{
    struct mem_store *store = mem_node_store(g.nodes[L]);
    const struct vsr_recovered *r = mem_store_recovered(store, sequence);
    CHECK(r != NULL && r->sequence == sequence);
    struct note note = {0};
    note.log_end = r->log_end;
    note.committed = r->hard.committed;
    note.view = r->hard.view;
    note.last_normal_view = r->hard.last_normal_view;
    note.clients_through = r->clients_through;
    note.checkpoint_op = r->checkpoint == NULL ? 0 : r->checkpoint->op;
    note.state = r->hard.state;
    for (uint64_t client = 1; client <= g.client; client++) {
        const struct vsr_client_record *record =
            mem_store_client(store, sequence, (struct vsr_id){client, 1});
        if (record != NULL) {
            CHECK(record->op <= r->clients_through);
            note.clients++;
        }
    }
    return note;
}

/* Runs L's operation k, and notes the revision that it made readable. */
static void note(size_t k)
{
    const struct vsr_op *op = mem_node_effect(g.nodes[L], k);
    uint64_t records = 0;
    if (op->type == VSR_OP_STORE) {
        const struct vsr_store *store = op->data;
        bool other = false;
        for (uint32_t i = 0; i < store->count; i++) {
            if (store->changes[i].type == VSR_STORE_APPEND)
                records += store->changes[i].count;
            else
                other = true;
        }
        records += other ? 1 : 0;
        if (store->sequence != g.noted + 1)
            return;
    }
    g.dropped |= op->type == VSR_OP_SNAPSHOT_DROP;
    if (!mem_node_execute(g.nodes[L], k, VSR_IO_OK) || records == 0)
        return;
    CHECK(mem_store_readable(mem_node_store(g.nodes[L])) == g.noted + 1);
    CHECK(++g.noted < NOTES);
    g.notes[g.noted] = look(g.noted);
    g.notes[g.noted].records = records;
}

/* Steps every member and the network until nothing is left. Checks nothing:
 * the tests do. */
static void pump(void)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            const struct mem_step s = mem_node_event(g.nodes[i], NULL);
            CHECK(s.result == VSR_OK || s.result == VSR_AGAIN);
            progress |= s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0;
            for (size_t k = 0; k < mem_node_effects(g.nodes[i]); k++) {
                if (g.held[i] != 0 &&
                    mem_node_effect(g.nodes[i], k)->type == g.held[i])
                    continue;
                if (g.noting && i == L)
                    note(k);
                if (mem_node_complete(g.nodes[i], k, VSR_IO_OK)) {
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
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(void)
{
    g.now += 5;
    for (uint32_t i = 0; i < NODES; i++) {
        uint32_t tries = 0;
        while (mem_node_time(g.nodes[i], g.now).consumed == 0)
            CHECK(++tries < 1000);
    }
    pump();
}

static void submit(uint32_t type, const void *body)
{
    const struct vsr_request request = {
        {{++g.client, 1}, 1}, status(P).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, g.client, &request,
                                    1};
    CHECK(mem_node_event(g.nodes[P], &event).consumed == 1);
    pump();
}

static void command(void)
{
    const struct vsr_span span = {"command", 7};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(VSR_REQUEST_COMMAND, &body);
}

/* Ticks until member i has an operation of this type, which stays there. */
static void await(uint32_t i, uint32_t type)
{
    g.held[i] = type;
    for (uint32_t k = 0; k < 100 && find(i, type) == SIZE_MAX; k++)
        tick();
    CHECK(find(i, type) != SIZE_MAX);
}

/* Member i's core is told that the application ran the next command, which it
 * didn't. */
static void overstate(uint32_t i)
{
    struct vsr_value results[8];
    const struct vsr_applied applied = {results, 1, 0};
    const uint64_t before = mem_node_applied(g.nodes[i]);
    CHECK(status(i).applied == before);
    g.held[i] = VSR_OP_APPLY;
    command();
    await(i, VSR_OP_APPLY);
    const size_t index = find(i, VSR_OP_APPLY);
    const struct vsr_apply *apply = mem_node_effect(g.nodes[i], index)->data;
    CHECK(apply->batch.count == 1);
    memset(results, 0, sizeof(results));
    CHECK(mem_node_notify(g.nodes[i], index, VSR_IO_OK, &applied).consumed ==
          1);
    CHECK(status(i).applied == before + 1);
    CHECK(mem_node_applied(g.nodes[i]) == before);
}

/* A group whose members have nothing yet. */
static void open_group(uint32_t durability)
{
    const struct vsr_membership seed = {0, members, NODES, 1};
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options(i + 1, &seed);
        options.durability = durability;
        g.nodes[i] = mem_cluster_add(g.cluster, &options);
    }
}

/* A group whose applications are all at LAST. */
static void start(void)
{
    open_group(VSR_DURABLE);
    tick();
    for (uint32_t i = 0; i < LAST; i++)
        command();
    for (uint32_t k = 0; k < 10; k++)
        tick();
    for (uint32_t i = 0; i < NODES; i++)
        CHECK(status(i).applied == LAST && status(i).checkpoint_op == 0);
    mem_cluster_check(g.cluster);
}

/* Until L has been told to install epoch 1 from nothing, and hasn't. */
static void install_pending(void)
{
    const struct vsr_membership next = {1, members, NODES, 1};
    g.cut = true;
    submit(VSR_REQUEST_RECONFIGURE, &next);
    CHECK(status(P).epoch == 1 && status(N).epoch == 1);
    CHECK(status(L).epoch == 0);
    g.cut = false;
    await(L, VSR_OP_SNAPSHOT_INSTALL);
    const struct vsr_snapshot_task *task =
        mem_node_effect(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL))->data;
    CHECK(task->op == 0 && mem_node_applied(g.nodes[L]) == LAST);
}

static void install_runs(void)
{
    CHECK(mem_node_execute(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL),
                           VSR_IO_OK));
    CHECK(mem_node_applied(g.nodes[L]) == 0);
}

static void install_completes(void)
{
    CHECK(mem_node_complete(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL),
                            VSR_IO_OK));
    CHECK(status(L).applied == 0);
}

static void caught_up(void)
{
    g.held[L] = 0;
    for (uint32_t k = 0; k < 200; k++) {
        if (status(L).state == VSR_STATE_NORMAL &&
            status(L).applied == status(P).applied)
            return;
        tick();
    }
    CHECK(false);
}

/* Whether a call aborts on a CHECK of this text. */
static void expect_abort(void (*call)(uint64_t), uint64_t argument,
                         const char *condition)
{
    char text[512];
    size_t length = 0;
    ssize_t got;
    int ends[2];
    int result;
    CHECK(pipe(ends) == 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(dup2(ends[1], STDERR_FILENO) == STDERR_FILENO);
        call(argument);
        _exit(0);
    }
    CHECK(close(ends[1]) == 0);
    while ((got = read(ends[0], text + length, sizeof(text) - 1 - length)) > 0)
        length += (size_t)got;
    CHECK(got == 0 && close(ends[0]) == 0);
    text[length] = '\0';
    CHECK(waitpid(child, &result, 0) == child);
    CHECK(WIFSIGNALED(result) && WTERMSIG(result) == SIGABRT);
    CHECK(strstr(text, condition) != NULL);
}

static void check(uint64_t unused)
{
    (void)unused;
    mem_cluster_check(g.cluster);
}

/* Whether mem_cluster_check aborts on the applied positions. */
static void expect_refusal(void)
{
    expect_abort(check, 0, "status.applied <= node->applied");
}

static void install_takes_back(void)
{
    start();
    install_pending();
    mem_cluster_check(g.cluster);
    install_runs();
    CHECK(status(L).applied == LAST);
    mem_cluster_check(g.cluster);
    install_completes();
    mem_cluster_check(g.cluster);
    caught_up();
    mem_cluster_check(g.cluster);
    mem_cluster_destroy(g.cluster);
}

static void refused_until_the_install_runs(int how)
{
    start();
    overstate(L);
    expect_refusal();
    install_pending();
    expect_refusal();
    CHECK(mem_node_execute(g.nodes[L], find(L, VSR_OP_SNAPSHOT_INSTALL), how));
    if (how == VSR_IO_OK)
        mem_cluster_check(g.cluster);
    else
        expect_refusal();
    mem_cluster_destroy(g.cluster);
}

static void refused_on_another_member(void)
{
    start();
    install_pending();
    install_runs();
    mem_cluster_check(g.cluster);
    overstate(N);
    CHECK(find(L, VSR_OP_SNAPSHOT_INSTALL) != SIZE_MAX);
    expect_refusal();
    mem_cluster_destroy(g.cluster);
}

static void refused_after_the_install(bool crash)
{
    start();
    install_pending();
    install_runs();
    if (crash) {
        mem_node_crash(g.nodes[L]);
        mem_cluster_check(g.cluster);
        CHECK(mem_node_restart(g.nodes[L], (struct vsr_id){9, 1}) == VSR_OK);
    } else {
        install_completes();
    }
    caught_up();
    mem_cluster_check(g.cluster);
    overstate(L);
    expect_refusal();
    mem_cluster_destroy(g.cluster);
}

/* A replicated group that has committed 2 * LAST commands, and of them L has
 * flushed LAST. L was told to keep the rest, or its RECLAIMs never run. */
static void start_unflushed(bool keep, uint64_t bound)
{
    open_group(VSR_REPLICATED);
    if (keep)
        mem_node_keep_unflushed(g.nodes[L]);
    mem_node_bound_log(g.nodes[L], bound);
    if (bound != 0)
        g.held[L] = VSR_OP_RECLAIM;
    g.noting = true;
    tick();
    for (uint32_t i = 0; i < LAST; i++)
        command();
    mem_node_flush(g.nodes[L]);
    for (uint32_t i = 0; i < LAST; i++)
        command();
    for (uint32_t k = 0; k < 10; k++)
        tick();
    CHECK(status(L).applied == 2 * LAST);
    g.noting = false;
}

static uint64_t durable(void)
{
    return mem_store_durable(mem_node_store(g.nodes[L]));
}

static uint64_t readable(void)
{
    return mem_store_readable(mem_node_store(g.nodes[L]));
}

/* L crashed keeping a revision: its store says what it said there, and holds
 * nothing of the later ones. */
static void expect_kept(uint64_t kept)
{
    struct note expected = g.notes[kept];
    expected.records = 0;
    CHECK(!mem_node_alive(g.nodes[L]));
    CHECK(durable() == kept && readable() == kept);
    const struct note found = look(kept);
    CHECK(memcmp(&found, &expected, sizeof(found)) == 0);
    for (uint64_t n = kept + 1; n <= g.noted; n++)
        CHECK(mem_store_recovered(mem_node_store(g.nodes[L]), n) == NULL);
    mem_cluster_check(g.cluster);
}

/* The members have executed the same ops, with the same results. */
static void expect_one_history(void)
{
    for (uint32_t i = 0; i < NODES; i++) {
        CHECK(status(i).applied == status(P).applied);
        CHECK(mem_node_checksum(g.nodes[i]) == mem_node_checksum(g.nodes[P]));
        for (uint64_t op = 1; op <= status(P).applied; op++) {
            const struct vsr_entry *entry = mem_node_history(g.nodes[i], op);
            CHECK(entry != NULL);
            CHECK(mem_entry_equal(entry, mem_node_history(g.nodes[P], op)));
        }
    }
    mem_cluster_check(g.cluster);
}

/* How far into the unflushed revisions the crash is. */
enum where { AT_DURABLE, BETWEEN, AT_READABLE, PLAIN };

static void crash_keeps(enum where where, uint64_t bound)
{
    start_unflushed(true, bound);
    struct mem_node *node = g.nodes[L];
    const uint64_t d = durable();
    const uint64_t r = readable();
    const uint64_t kept = where == AT_READABLE ? r
                          : where == BETWEEN   ? d + (r - d) / 2
                                               : d;
    CHECK(d > 1 && r > d + 3 && r == g.noted);
    CHECK(g.notes[d].committed < g.notes[r].committed);
    /* Without a bound, RECLAIMs passed every revision but these two. */
    for (uint64_t n = d + 1; n < r; n++)
        CHECK((mem_store_recovered(mem_node_store(node), n) == NULL) ==
              (bound == 0));
    if (where == PLAIN)
        mem_node_crash(node);
    else
        mem_node_crash_keep(node, kept);
    expect_kept(kept);
    if (bound != 0) {
        uint64_t records = 0;
        for (uint64_t n = 1; n <= kept; n++)
            records += g.notes[n].records;
        CHECK(mem_node_log_used(node) == records);
    }

    /* The next STORE is kept + 1, or the store refuses it. */
    g.held[L] = VSR_OP_STORE;
    CHECK(mem_node_restart(node, (struct vsr_id){9, 1}) == VSR_OK);
    command();
    await(L, VSR_OP_STORE);
    const struct vsr_store *next =
        mem_node_effect(node, find(L, VSR_OP_STORE))->data;
    CHECK(next->sequence == kept + 1);
    caught_up();
    for (uint32_t i = 0; i < LAST; i++)
        command();
    caught_up();
    CHECK(status(L).applied == 3 * LAST + 1);
    expect_one_history();
    /* RECLAIMs run again, and a bounded log frees what they pass. */
    if (bound != 0) {
        CHECK(durable() > kept);
        CHECK(mem_node_log_room(node) > 0);
    }
    mem_cluster_destroy(g.cluster);
}

/* Has L take a checkpoint of all that it applied. */
static void checkpoint(void)
{
    const struct vsr_event event = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(g.nodes[L], &event).consumed == 1);
    pump();
    CHECK(status(L).checkpoint_op == status(L).applied);
}

static void kept_before_a_drop(void)
{
    open_group(VSR_REPLICATED);
    mem_node_keep_unflushed(g.nodes[L]);
    g.noting = true;
    tick();
    for (uint32_t i = 0; i < LAST; i++)
        command();
    tick();
    checkpoint();
    const uint64_t first = status(L).checkpoint_op;
    CHECK(first != 0 && !g.dropped);
    for (uint32_t i = 0; i < LAST; i++)
        command();
    tick();
    checkpoint();
    for (uint32_t k = 0; k < 10; k++)
        tick();
    CHECK(status(L).checkpoint_op > first && g.dropped);
    g.noting = false;
    uint64_t kept = g.noted;
    while (kept > 0 && g.notes[kept].checkpoint_op != first)
        kept--;
    CHECK(kept > durable() && kept < readable());
    mem_node_crash_keep(g.nodes[L], kept);
    expect_kept(kept);
    CHECK(mem_node_restart(g.nodes[L], (struct vsr_id){9, 1}) == VSR_OK);
    command();
    caught_up();
    expect_one_history();
    mem_cluster_destroy(g.cluster);
}

static void crash_keep(uint64_t sequence)
{
    mem_node_crash_keep(g.nodes[L], sequence);
}

static void keep_refused(void)
{
    start_unflushed(false, 0);
    expect_abort(crash_keep, durable() - 1, "sequence >= store->durable");
    expect_abort(crash_keep, readable() + 1, "sequence <= store->readable");
    expect_abort(crash_keep, durable() + 1, "!= NULL");
    mem_cluster_destroy(g.cluster);
}

static void seed_history(uint32_t index, uint32_t number, uint64_t survived,
                         uint64_t different, bool moved)
{
    const struct vsr_membership seed = {0, members, NODES, 1};
    struct vsr_options options = mem_options(index + 1, &seed);
    const struct vsr_epoch epoch = {&seed, NULL, 0, VSR_EPOCH_STEADY, 0};
    const struct vsr_store_identity identity = {options.cluster, index + 1,
                                                VSR_DURABLE, 0};
    const uint64_t view = VSR_VIEW_FIRST(number);
    const uint32_t through = moved ? LAST + 1 : LAST;
    const struct vsr_hard_state initial = {
        .epoch = &epoch, .state = VSR_HARD_NORMAL, .role = VSR_MEMBER_FULL};
    const struct vsr_hard_state final = {.view = view,
                                         .last_normal_view = view,
                                         .committed = through,
                                         .survived = survived,
                                         .epoch = &epoch,
                                         .state = VSR_HARD_NORMAL,
                                         .role = VSR_MEMBER_FULL};
    const struct vsr_span spans[] = {{"same", 4}, {"different", 9}};
    const struct vsr_blob bodies[] = {{&spans[0], 4, 1, 0},
                                      {&spans[1], 9, 1, 0}};
    struct vsr_entry entries[LAST + 1];
    for (uint64_t op = 1; op <= through; op++) {
        const bool changed = op == different;
        entries[op - 1] =
            (struct vsr_entry){op,
                               0,
                               changed || op > LAST ? view : 0,
                               {{changed ? 2 : 1, 1}, op > LAST ? LAST : op},
                               VSR_REQUEST_COMMAND,
                               0,
                               &bodies[changed]};
    }
    const struct vsr_change first[] = {{VSR_STORE_IDENTITY, 1, 0, &identity},
                                       {VSR_STORE_HARD_STATE, 1, 0, &initial}};
    const struct vsr_change second[] = {{VSR_STORE_APPEND, through, 1, entries},
                                        {VSR_STORE_HARD_STATE, 1, 0, &final}};
    const struct vsr_store tx1 = {1, first, 2, 0};
    const struct vsr_store tx2 = {2, second, 2, 0};
    struct mem_node *node = g.nodes[index] =
        mem_cluster_add(g.cluster, &options);
    mem_node_crash(node);
    mem_node_seed_store(node, &tx1);
    mem_node_seed_store(node, &tx2);
    CHECK(mem_node_restart(node, (struct vsr_id){index + 1, 2}) == VSR_OK);
    CHECK(mem_node_time(node, 0).consumed == 1);
    /* Run this replica alone without delivering any of its messages. */
    for (uint32_t k = 0; k < 100; k++) {
        const struct vsr_status s = status(index);
        if (s.state == VSR_STATE_NORMAL && s.applied == through) {
            CHECK(s.restart == number && s.survived == survived);
            return;
        }
        mem_node_event(node, NULL);
        for (size_t j = 0; j < mem_node_effects(node); j++) {
            if (mem_node_complete(node, j, VSR_IO_OK))
                break;
        }
    }
    CHECK(false);
}

enum history_case {
    DIFFERENT_TAIL,
    MOVED_TAIL,
    DIFFERENT_PREFIX,
    SAME_RESTART,
    DIFFERENT_S
};

static void restart_histories(uint64_t which)
{
    memset(&g, 0, sizeof(g));
    g.cluster = mem_cluster_create();
    const bool same = which == SAME_RESTART || which == DIFFERENT_S;
    seed_history(P, same ? 1 : 0, same ? 3 : 0, 0, false);
    seed_history(N, 1, which == DIFFERENT_S ? 2 : 3,
                 which == DIFFERENT_PREFIX ? 3
                 : which == DIFFERENT_S    ? 0
                                           : 4,
                 which == MOVED_TAIL);
    mem_cluster_check(g.cluster);
    mem_cluster_destroy(g.cluster);
}

int main(void)
{
    install_takes_back();
    refused_until_the_install_runs(VSR_IO_OK);
    refused_until_the_install_runs(VSR_IO_FAILED);
    refused_on_another_member();
    refused_after_the_install(false);
    refused_after_the_install(true);
    for (enum where where = AT_DURABLE; where <= PLAIN; where++) {
        crash_keeps(where, 0);
        crash_keeps(where, BOUND);
    }
    kept_before_a_drop();
    keep_refused();
    restart_histories(DIFFERENT_TAIL);
    restart_histories(MOVED_TAIL);
    expect_abort(restart_histories, DIFFERENT_PREFIX, "mem_entry_equal");
    expect_abort(restart_histories, SAME_RESTART, "mem_entry_equal");
    expect_abort(restart_histories, DIFFERENT_S, "survived");
    return 0;
}
