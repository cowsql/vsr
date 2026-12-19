/* fork, pipe, dup2 and waitpid under -std=c11. */
#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include "lib/check.h"
#include "lib/memory.h"

#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * The in-memory storage oracle and graph cloning of tests/lib/memory, the
 * reference every in-memory host test trusts: complete copies of borrowed
 * graphs, segmented blobs, the readable and durable frontiers with
 * out-of-order submission, crash, a crash that keeps a part of what wasn't
 * synced, loss of the medium, atomic revisions and their indexes,
 * restore of a checkpoint with its suffix, a witness's restore of a
 * remote anchor, and a later restart's restore to a lower or empty base.
 * It also checks the transactions the store refuses as CORRUPT (a view,
 * phase or membership regression, a role that changes once STEADY, a
 * client result that changes) without making them readable.
 */

static const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership membership = {0, members, 1, 0};
static const struct vsr_epoch epoch = {&membership, NULL, 0, VSR_EPOCH_STEADY,
                                       0};
static const struct vsr_id client_id = {10, 20};

static struct vsr_hard_state hard_state(uint64_t committed)
{
    return (struct vsr_hard_state){.committed = committed,
                                   .epoch = &epoch,
                                   .state = VSR_HARD_NORMAL,
                                   .role = VSR_MEMBER_FULL};
}

static void initialize_as(struct mem_store *store, uint32_t role)
{
    const struct vsr_store_identity identity = {{1, 2}, 1, VSR_DURABLE, 0};
    struct vsr_hard_state hard = hard_state(0);
    const struct vsr_change changes[] = {{VSR_STORE_IDENTITY, 1, 0, &identity},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store transaction = {1, changes, 2, 0};
    hard.role = role;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
}

static void initialize(struct mem_store *store)
{
    initialize_as(store, VSR_MEMBER_FULL);
}

static void test_graph_copy(void)
{
    struct mem_graph *graph = mem_graph_create();
    unsigned char bytes[] = {1, 2, 3, 4};
    const struct vsr_span spans[] = {{bytes, 1}, {bytes + 1, 3}};
    const struct vsr_blob blob = {spans, 4, 2, 0};
    struct vsr_entry entry = {1, 0,    0, {{10, 20}, 1}, VSR_REQUEST_COMMAND,
                              0, &blob};
    const struct vsr_checkpoint checkpoint = {{70, 1}, 0, 0, &epoch, blob};
    const struct vsr_log_state state = {.revision = {{80, 1}, 2},
                                        .log_begin = 1,
                                        .log_end = 2,
                                        .epoch = &epoch,
                                        .entries = {&entry, 1, 0},
                                        .checkpoint = &checkpoint};
    const struct vsr_recovery recovery = {{{90, 1}, 1}, &state};
    const struct vsr_message message = {
        {1, 2}, 0, 0, 1, VSR_MSG_RECOVERY_RESPONSE, 0, 1, &recovery};
    const struct vsr_message *copied = mem_clone(graph, MEM_MESSAGE, &message);
    const struct vsr_recovery *copied_recovery = copied->body;
    const struct vsr_log_state *copied_state = copied_recovery->state;
    const struct vsr_entry *copied_entry = copied_state->entries.entries;
    const struct vsr_blob *copied_blob = copied_entry->body;
    CHECK(copied != &message && copied_recovery != &recovery);
    CHECK(copied_state != &state && copied_entry != &entry);
    CHECK(copied_state->epoch != &epoch);
    CHECK(copied_state->epoch->current->members != members);
    CHECK(copied_state->checkpoint != &checkpoint);
    CHECK(mem_entry_equal(copied_entry, &entry));
    CHECK(copied_blob->spans[0].data != spans[0].data);
    bytes[0] = 99;
    entry.op = 9;
    CHECK(copied_entry->op == 1);
    CHECK(*(const unsigned char *)copied_blob->spans[0].data == 1);
    CHECK(*(const unsigned char *)copied_state->checkpoint->manifest.spans[0]
               .data == 1);
    mem_graph_destroy(graph);
}

static void test_blob_segmentation(void)
{
    const char text[] = "deterministic";
    const struct vsr_span a_spans[] = {{text, 13}};
    const struct vsr_span b_spans[] = {{text, 2}, {text + 2, 4}, {text + 6, 7}};
    const struct vsr_span bad_spans[] = {{"Deterministic", 13}};
    const struct vsr_blob a = {a_spans, 13, 1, 0};
    const struct vsr_blob b = {b_spans, 13, 3, 0};
    const struct vsr_blob bad = {bad_spans, 13, 1, 0};
    const struct vsr_blob empty = {0};
    CHECK(mem_blob_equal(&a, &b));
    CHECK(!mem_blob_equal(&a, &bad));
    CHECK(!mem_blob_equal(&a, &empty));
    CHECK(mem_blob_equal(&empty, &empty));
}

static void test_transaction_frontiers(void)
{
    struct mem_store *store = mem_store_create();
    const struct vsr_blob command = {0};
    const struct vsr_entry entries[] = {
        {1, 0, 0, {{10, 20}, 1}, VSR_REQUEST_COMMAND, 0, &command},
        {2, 0, 0, {{10, 20}, 2}, VSR_REQUEST_COMMAND, 0, &command}};
    const struct vsr_change append = {VSR_STORE_APPEND, 2, 1, entries};
    const struct vsr_store second = {2, &append, 1, 0};
    const struct vsr_hard_state hard = hard_state(1);
    const struct vsr_change commit = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    const struct vsr_store third = {3, &commit, 1, 0};
    struct mem_graph *graph = mem_graph_create();
    struct vsr_loaded *loaded = NULL;
    const struct vsr_store_read recovery = {
        0, 0, 0, {0, 0}, 0, VSR_LOAD_RECOVERY, 1};
    CHECK(mem_store_load(store, &recovery, graph, &loaded) == VSR_IO_NOT_FOUND);
    initialize(store);
    CHECK(mem_store_durable(store) == 0);
    CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
    CHECK(mem_store_readable(store) == 1);
    CHECK(mem_store_sync(store, 3) == VSR_IO_RETRY);
    CHECK(mem_store_submit(store, &second) == VSR_IO_OK);
    CHECK(mem_store_readable(store) == 3);
    CHECK(mem_store_recovered(store, 1)->log_end == 1);
    CHECK(mem_store_recovered(store, 2)->hard.committed == 0);
    CHECK(mem_store_recovered(store, 3)->hard.committed == 1);
    CHECK(mem_store_sync(store, 2) == VSR_IO_OK);
    CHECK(mem_store_durable(store) == 2);
    mem_store_crash(store);
    CHECK(mem_store_readable(store) == 2 && mem_store_durable(store) == 2);
    CHECK(mem_store_recovered(store, 3) == NULL);
    CHECK(mem_store_load(store, &recovery, graph, &loaded) == VSR_IO_OK);
    CHECK(loaded->sequence == 2 && loaded->count == 1);
    CHECK(((const struct vsr_recovered *)loaded->items)->hard.committed == 0);
    CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
    CHECK(mem_store_sync(store, 3) == VSR_IO_OK);
    mem_store_reclaim(store, 3);
    CHECK(mem_store_recovered(store, 1) == NULL);
    CHECK(mem_store_recovered(store, 3) != NULL);
    /* A loaded graph is independent of both crash truncation and reclaim. */
    CHECK(((const struct vsr_recovered *)loaded->items)->sequence == 2);
    mem_graph_destroy(graph);
    mem_store_destroy(store);
}

static void test_atomicity_and_indexes(void)
{
    struct mem_store *store = mem_store_create();
    struct mem_graph *graph = mem_graph_create();
    const struct vsr_span span = {"abc", 3};
    const struct vsr_blob command = {&span, 3, 1, 0};
    const struct vsr_entry entries[] = {
        {1, 0, 0, {{10, 20}, 1}, VSR_REQUEST_COMMAND, 0, &command},
        {2, 0, 0, {{10, 20}, 2}, VSR_REQUEST_COMMAND, 0, &command},
        {3, 0, 0, {{10, 20}, 3}, VSR_REQUEST_COMMAND, 0, &command}};
    const struct vsr_hard_state hard = hard_state(1);
    const struct vsr_change changes[] = {{VSR_STORE_APPEND, 3, 1, entries},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store second = {2, changes, 2, 0};
    struct vsr_loaded *loaded;
    struct vsr_store_read read = {2, 1, 4, {0, 0}, 4, VSR_LOAD_LOG, 3};
    initialize(store);
    CHECK(mem_store_submit(store, &second) == VSR_IO_OK);
    CHECK(mem_store_load(store, &read, graph, &loaded) == VSR_IO_OK);
    CHECK(loaded->count == 1 && loaded->next == 2);
    CHECK(mem_entry_equal(loaded->items, &entries[0]));
    /* Empty ranges are successful complete scans, including log_end. */
    read.first = 4;
    read.end = 4;
    CHECK(mem_store_load(store, &read, graph, &loaded) == VSR_IO_OK);
    CHECK(loaded->count == 0 && loaded->next == 4 && loaded->items == NULL);
    read = (struct vsr_store_read){2, 0, 0, client_id, 8, VSR_LOAD_REQUEST, 1};
    CHECK(mem_store_load(store, &read, graph, &loaded) == VSR_IO_OK);
    CHECK(((const struct vsr_entry *)loaded->items)->request.number == 3);
    {
        const struct vsr_change bad_changes[] = {
            {VSR_STORE_TRUNCATE, 0, 3, NULL}, {VSR_STORE_TRUNCATE, 0, 1, NULL}};
        const struct vsr_store bad = {3, bad_changes, 2, 0};
        CHECK(mem_store_submit(store, &bad) == VSR_IO_CORRUPT);
        CHECK(mem_store_readable(store) == 2);
        CHECK(mem_store_entry(store, 2, 3) != NULL);
    }
    {
        const struct vsr_change truncate = {VSR_STORE_TRUNCATE, 0, 3, NULL};
        const struct vsr_store third = {3, &truncate, 1, 0};
        CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
        read.sequence = 3;
        CHECK(mem_store_load(store, &read, graph, &loaded) == VSR_IO_OK);
        CHECK(((const struct vsr_entry *)loaded->items)->request.number == 2);
        CHECK(mem_store_entry(store, 2, 3) != NULL);
        CHECK(mem_store_entry(store, 3, 3) == NULL);
    }
    {
        const struct vsr_client_record records[] = {
            {{{10, 20}, 2}, 2, {{0}, 42, 0}}, {{{10, 20}, 1}, 1, {{0}, 17, 0}}};
        const struct vsr_change clients = {VSR_STORE_CLIENTS, 2, 0, records};
        const struct vsr_store fourth = {4, &clients, 1, 0};
        CHECK(mem_store_submit(store, &fourth) == VSR_IO_OK);
        CHECK(mem_store_client(store, 4, client_id)->request.number == 2);
        CHECK(mem_store_client(store, 4, client_id)->result.code == 42);
        CHECK(mem_store_client(store, 3, client_id) == NULL);
        read =
            (struct vsr_store_read){4, 0, 0, {50, 60}, 8, VSR_LOAD_CLIENT, 1};
        CHECK(mem_store_load(store, &read, graph, &loaded) == VSR_IO_OK);
        CHECK(loaded->count == 0 && loaded->items == NULL);
    }
    mem_store_destroy(store);
    /* Last copied result remains valid after destruction of the whole store. */
    CHECK(loaded->sequence == 4);
    mem_graph_destroy(graph);
}

static void test_checkpoint_restore_suffix(void)
{
    struct mem_store *store = mem_store_create();
    const struct vsr_blob command = {0};
    const struct vsr_entry entries[] = {
        {1, 0, 0, {{10, 20}, 1}, VSR_REQUEST_COMMAND, 0, &command},
        {2, 0, 0, {{10, 20}, 2}, VSR_REQUEST_COMMAND, 0, &command},
        {3, 0, 0, {{10, 20}, 3}, VSR_REQUEST_COMMAND, 0, &command},
        {4, 0, 0, {{10, 20}, 4}, VSR_REQUEST_COMMAND, 0, &command},
        {5, 0, 0, {{10, 20}, 5}, VSR_REQUEST_COMMAND, 0, &command}};
    const struct vsr_hard_state hard = hard_state(4);
    const struct vsr_change changes[] = {{VSR_STORE_APPEND, 5, 1, entries},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store second = {2, changes, 2, 0};
    const struct vsr_checkpoint checkpoint = {{70, 80}, 2, 0, &epoch, {0}};
    const struct vsr_client_record client = {{{10, 20}, 2}, 2, {{0}, 2, 0}};
    initialize(store);
    CHECK(mem_store_submit(store, &second) == VSR_IO_OK);
    mem_store_checkpoint(store, &checkpoint, &client, 1);
    {
        const struct vsr_change restore[] = {
            {VSR_STORE_RESTORE_CHECKPOINT, 1, 0, &checkpoint},
            {VSR_STORE_HARD_STATE, 1, 0, &hard}};
        const struct vsr_store third = {3, restore, 2, 0};
        CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
        CHECK(mem_store_recovered(store, 3)->log_begin == 3);
        CHECK(mem_store_recovered(store, 3)->log_end == 6);
        CHECK(mem_store_recovered(store, 3)->hard.committed == 4);
        CHECK(mem_store_entry(store, 3, 2) == NULL);
        CHECK(mem_entry_equal(mem_store_entry(store, 3, 3), &entries[2]));
        CHECK(mem_entry_equal(mem_store_entry(store, 3, 5), &entries[4]));
        CHECK(mem_store_client(store, 3, client_id)->request.number == 2);
        CHECK(mem_store_entry(store, 2, 1) != NULL);
    }
    CHECK(mem_store_sync(store, 3) == VSR_IO_OK);
    mem_store_crash(store);
    CHECK(mem_store_recovered(store, 3)->checkpoint->op == 2);
    CHECK(mem_store_entry(store, 3, 4)->op == 4);
    /* A lost medium takes the synced revisions and the snapshot with it, and
     * the store takes a first transaction again. */
    mem_store_lose(store);
    CHECK(mem_store_readable(store) == 0 && mem_store_durable(store) == 0);
    CHECK(mem_store_recovered(store, 3) == NULL);
    CHECK(mem_store_entry(store, 3, 4) == NULL);
    initialize(store);
    CHECK(mem_store_entry(store, 1, 4) == NULL);
    mem_store_destroy(store);
}

/* The old history has committed through 4, kept an uncommitted op 5, and
 * published a checkpoint at 2. A trim can make the old log start at 3. */
static const struct vsr_blob empty_command = {0};
static const struct vsr_entry old_entries[] = {
    {1, 0, 0, {{10, 20}, 1}, VSR_REQUEST_COMMAND, 0, &empty_command},
    {2, 0, 0, {{10, 20}, 2}, VSR_REQUEST_COMMAND, 0, &empty_command},
    {3, 0, 0, {{10, 20}, 3}, VSR_REQUEST_COMMAND, 0, &empty_command},
    {4, 0, 0, {{30, 40}, 1}, VSR_REQUEST_COMMAND, 0, &empty_command},
    {5, 0, 0, {{10, 20}, 4}, VSR_REQUEST_COMMAND, 0, &empty_command}};
static const struct vsr_client_record old_results[] = {
    {{{10, 20}, 1}, 1, {{0}, 41, 0}}, {{{30, 40}, 1}, 4, {{0}, 44, 0}}};
static const struct vsr_checkpoint old_anchor = {{70, 2}, 2, 0, &epoch, {0}};

static struct mem_store *before_restore(bool trimmed)
{
    struct mem_store *store = mem_store_create();
    const struct vsr_hard_state hard = hard_state(4);
    const struct vsr_change append[] = {{VSR_STORE_APPEND, 5, 1, old_entries},
                                        {VSR_STORE_HARD_STATE, 1, 0, &hard},
                                        {VSR_STORE_CLIENTS, 2, 0, old_results}};
    const struct vsr_store second = {2, append, 3, 0};
    const struct vsr_change publish[] = {
        {VSR_STORE_PUBLISH_CHECKPOINT, 1, 0, &old_anchor},
        {VSR_STORE_TRIM, 0, 3, NULL}};
    const struct vsr_store third = {3, publish, trimmed ? 2 : 1, 0};
    initialize(store);
    CHECK(mem_store_submit(store, &second) == VSR_IO_OK);
    mem_store_checkpoint(store, &old_anchor, old_results, 1);
    CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
    CHECK(mem_store_sync(store, 3) == VSR_IO_OK);
    return store;
}

static void expect_latest_request(const struct mem_store *store,
                                  uint64_t sequence, struct vsr_id id,
                                  const struct vsr_entry *expected)
{
    struct mem_graph *graph = mem_graph_create();
    const struct vsr_store_read read = {.sequence = sequence,
                                        .client = id,
                                        .type = VSR_LOAD_REQUEST,
                                        .max_count = 1,
                                        .max_bytes = 8};
    struct vsr_loaded *loaded;
    CHECK(mem_store_load(store, &read, graph, &loaded) == VSR_IO_OK);
    CHECK(loaded->sequence == sequence);
    if (expected == NULL)
        CHECK(loaded->count == 0 && loaded->items == NULL);
    else
        CHECK(loaded->count == 1 && mem_entry_equal(loaded->items, expected));
    mem_graph_destroy(graph);
}

static void test_restore_bases(void)
{
    /* On either side of the old start/end and on the boundaries. A
     * checkpoint at zero and the empty base are distinct. */
    static const struct {
        uint64_t begin, end;
        bool trimmed, checkpoint;
    } cases[] = {
        {2, 2, true, true},  {3, 6, true, true},   {4, 6, true, true},
        {6, 6, true, true},  {7, 7, true, true},   {8, 8, true, true},
        {1, 1, true, false}, {1, 6, false, false}, {1, 6, false, true}};
    /* Same client, request number, and op as the first old result, but a
     * different result; neither keeping nor merging with the old table works. */
    const struct vsr_client_record restored = {{{10, 20}, 1}, 1, {{0}, 91, 0}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        const uint64_t begin = cases[i].begin;
        const uint64_t end = cases[i].end;
        const uint64_t base = begin - 1;
        struct mem_store *store = before_restore(cases[i].trimmed);
        struct mem_graph *graph = mem_graph_create();
        const struct vsr_checkpoint checkpoint = {
            {71, base}, base, 0, &epoch, {0}};
        const bool has_clients = cases[i].checkpoint && base != 0;
        struct vsr_hard_state hard = hard_state(base);
        hard.view = VSR_VIEW_FIRST(1);
        hard.state = VSR_HARD_RECOVERING;
        const struct vsr_change changes[] = {
            {VSR_STORE_RESTORE_CHECKPOINT, cases[i].checkpoint ? 1 : 0, 0,
             cases[i].checkpoint ? &checkpoint : NULL},
            {VSR_STORE_HARD_STATE, 1, 0, &hard}};
        const struct vsr_store transaction = {4, changes, 2, 0};
        if (cases[i].checkpoint)
            mem_store_checkpoint(store, &checkpoint,
                                 has_clients ? &restored : NULL,
                                 has_clients ? 1 : 0);
        CHECK(mem_store_validate(store, &transaction) == VSR_IO_OK);
        CHECK(mem_store_readable(store) == 3 && mem_store_durable(store) == 3);
        CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);

        const struct vsr_recovered *prior = mem_store_recovered(store, 3);
        CHECK(prior != NULL && prior->checkpoint != NULL);
        CHECK(prior->checkpoint->id.hi == 70 && prior->checkpoint->op == 2);
        CHECK(prior->hard.committed == 4 && prior->clients_through == 4);
        CHECK(prior->log_begin == (cases[i].trimmed ? 3 : 1));
        CHECK(prior->log_end == 6);
        for (uint64_t op = prior->log_begin; op < 6; op++) {
            const struct vsr_entry *entry = mem_store_entry(store, 3, op);
            CHECK(entry != NULL &&
                  mem_entry_equal(entry, &old_entries[op - 1]));
        }
        CHECK(mem_store_client(store, 3, client_id)->result.code == 41);
        CHECK(mem_store_client(store, 3, old_results[1].request.client)
                  ->result.code == 44);
        expect_latest_request(store, 3, client_id, &old_entries[4]);

        CHECK(mem_store_sync(store, 4) == VSR_IO_OK);
        mem_store_crash(store);
        const struct vsr_store_read recover = {.type = VSR_LOAD_RECOVERY,
                                               .max_count = 1};
        struct vsr_loaded *loaded;
        CHECK(mem_store_load(store, &recover, graph, &loaded) == VSR_IO_OK);
        CHECK(loaded->sequence == 4 && loaded->count == 1);
        const struct vsr_recovered *saved = loaded->items;
        CHECK(saved->log_begin == begin && saved->log_end == end);
        CHECK(saved->hard.committed == base && saved->hard.view == hard.view);
        CHECK(saved->hard.last_normal_view == 0);
        CHECK((saved->checkpoint != NULL) == cases[i].checkpoint);
        if (saved->checkpoint != NULL) {
            CHECK(saved->checkpoint->id.hi == 71);
            CHECK(saved->checkpoint->id.lo == base);
            CHECK(saved->checkpoint->op == base);
        }
        CHECK(saved->clients_through == (has_clients ? 1 : 0));
        const struct vsr_client_record *client =
            mem_store_client(store, 4, client_id);
        CHECK((client != NULL) == has_clients);
        if (client != NULL) {
            CHECK(client->op == 1 && client->request.number == 1);
            CHECK(client->result.code == 91);
        }
        CHECK(mem_store_client(store, 4, old_results[1].request.client) ==
              NULL);
        for (uint64_t op = 1; op <= 8; op++) {
            const struct vsr_entry *entry = mem_store_entry(store, 4, op);
            if (op >= begin && op < end) {
                CHECK(entry != NULL &&
                      mem_entry_equal(entry, &old_entries[op - 1]));
            } else {
                CHECK(entry == NULL);
            }
        }
        expect_latest_request(store, 4, client_id,
                              begin < end ? &old_entries[4] : NULL);
        expect_latest_request(store, 4, old_results[1].request.client,
                              begin <= 4 && 4 < end ? &old_entries[3] : NULL);
        mem_graph_destroy(graph);
        mem_store_destroy(store);
    }
}

static void expect_bad_restore(struct mem_store *store,
                               const struct vsr_change *changes, uint32_t count)
{
    const struct vsr_store transaction = {4, changes, count, 0};
    CHECK(mem_store_validate(store, &transaction) == VSR_IO_CORRUPT);
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    CHECK(mem_store_readable(store) == 3 && mem_store_durable(store) == 3);
    CHECK(mem_store_recovered(store, 4) == NULL);
    CHECK(mem_store_recovered(store, 3)->hard.committed == 4);
    CHECK(mem_store_client(store, 3, client_id)->result.code == 41);
}

static void test_restore_guards(void)
{
    struct mem_store *store = before_restore(false);
    struct vsr_hard_state hard = hard_state(4);
    struct vsr_change changes[] = {
        {VSR_STORE_RESTORE_CHECKPOINT, 1, 0, &old_anchor},
        {VSR_STORE_HARD_STATE, 1, 0, &hard},
        {VSR_STORE_CLIENTS, 1, 0, old_results}};
    expect_bad_restore(store, changes, 1); /* No hard state. */
    expect_bad_restore(store, changes, 3); /* Additional change. */
    changes[1] = changes[0];
    expect_bad_restore(store, changes, 2); /* Two RESTOREs, no hard state. */
    changes[1] = (struct vsr_change){VSR_STORE_HARD_STATE, 1, 0, &hard};
    changes[0].first = 1;
    expect_bad_restore(store, changes, 2);
    changes[0].first = 0;
    changes[1].first = 1;
    expect_bad_restore(store, changes, 2);
    changes[1].first = 0;
    changes[0].count = 0;
    expect_bad_restore(store, changes, 2); /* Empty base with data. */
    changes[0].count = 1;
    changes[0].data = NULL;
    expect_bad_restore(store, changes, 2); /* Missing checkpoint data. */
    changes[0].data = &old_anchor;
    changes[0].count = 2;
    expect_bad_restore(store, changes, 2);
    changes[0].count = 1;

    hard.committed = 2;
    hard.state = VSR_HARD_RECOVERING;
    hard.view = 7;
    expect_bad_restore(store, changes, 2); /* Greater view, same restart. */
    hard.view = VSR_VIEW_FIRST(1) + 1;
    hard.last_normal_view = VSR_VIEW_FIRST(1);
    expect_bad_restore(store, changes, 2); /* Both in a nonzero restart. */
    hard.last_normal_view = 0;
    expect_bad_restore(store, changes + 1, 1); /* No RESTORE. */
    hard.committed = 1;
    expect_bad_restore(store, changes, 2); /* Commitment below the base. */

    hard.committed = 2;
    const struct vsr_change reversed[] = {changes[1], changes[0]};
    const struct vsr_store valid = {4, reversed, 2, 0};
    CHECK(mem_store_submit(store, &valid) == VSR_IO_OK);
    CHECK(mem_store_recovered(store, 4)->hard.committed == 2);
    CHECK(mem_store_recovered(store, 4)->log_begin == 3);
    CHECK(mem_store_recovered(store, 4)->log_end == 6);
    mem_store_destroy(store);
}

/* A persisted restart report is owned by the revision, not the transaction
 * descriptor. It survives the store crash/recovery path unchanged. */
static void test_restart_hard_state(void)
{
    const uint64_t view = VSR_VIEW_FIRST(2) + 7;
    struct mem_store *store = mem_store_create();
    struct mem_graph *graph = mem_graph_create();
    struct vsr_loaded *loaded = NULL;
    const struct vsr_store_read recovery = {.type = VSR_LOAD_RECOVERY,
                                            .max_count = 1};
    const struct vsr_entry entry = {
        .op = 1, .view = view, .type = VSR_REQUEST_NOOP};
    struct vsr_hard_state hard = hard_state(1);
    hard.view = hard.last_normal_view = view;
    hard.promised = VSR_VIEW_FIRST(3) + 3;
    hard.survived = 1;
    hard.origin = 1;
    hard.partial = 1;
    hard.recovery_owed = VSR_OWED_STORE;
    const struct vsr_change changes[] = {{VSR_STORE_APPEND, 1, 1, &entry},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store transaction = {2, changes, 2, 0};
    const struct vsr_store next = {3, &changes[1], 1, 0};
    initialize(store);
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    CHECK(mem_store_sync(store, 2) == VSR_IO_OK);

    hard.promised--;
    CHECK(mem_store_submit(store, &next) == VSR_IO_CORRUPT);
    hard.promised++;
    hard.survived++;
    CHECK(mem_store_submit(store, &next) == VSR_IO_CORRUPT);
    hard.survived--;
    hard.partial++;
    CHECK(mem_store_submit(store, &next) == VSR_IO_CORRUPT);
    hard = hard_state(0);

    mem_store_crash(store);
    CHECK(mem_store_load(store, &recovery, graph, &loaded) == VSR_IO_OK);
    CHECK(loaded->sequence == 2 && loaded->count == 1);
    const struct vsr_recovered *saved = loaded->items;
    CHECK(saved->hard.promised == VSR_VIEW_FIRST(3) + 3);
    CHECK(saved->hard.survived == 1 && saved->hard.origin == 1);
    CHECK(saved->hard.partial == 1 &&
          saved->hard.recovery_owed == VSR_OWED_STORE);
    mem_graph_destroy(graph);
    mem_store_destroy(store);
}

static void test_storage_rejects_regressions(void)
{
    struct mem_store *store = mem_store_create();
    struct vsr_hard_state hard = hard_state(0);
    struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    struct vsr_store transaction = {2, &change, 1, 0};
    initialize(store);
    hard.view = 2;
    hard.last_normal_view = 2;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    transaction.sequence = 3;
    hard.view = 1;
    hard.last_normal_view = 1;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    CHECK(mem_store_recovered(store, 2)->hard.view == 2);
    /* Nor does a RECOVERING record go below the last normal view. */
    hard.state = VSR_HARD_RECOVERING;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    {
        const struct vsr_member replacement_member = {9, VSR_MEMBER_FULL, 0};
        const struct vsr_membership replacement = {0, &replacement_member, 1,
                                                   0};
        const struct vsr_epoch replacement_epoch = {&replacement, NULL, 0,
                                                    VSR_EPOCH_STEADY, 0};
        hard = hard_state(0);
        hard.view = 2;
        hard.last_normal_view = 2;
        hard.epoch = &replacement_epoch;
        CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    }
    mem_store_destroy(store);
}

/* A view that was stored but never normal falls in a RECOVERING record only. */
static void test_recovery_lowers_view(void)
{
    struct mem_store *store = mem_store_create();
    struct vsr_hard_state hard = hard_state(0);
    const struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    struct vsr_store transaction = {2, &change, 1, 0};
    initialize(store);
    hard.state = VSR_HARD_RECOVERING;
    hard.view = 2;
    hard.last_normal_view = 1;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    transaction.sequence = 3;
    hard.view = 1;
    hard.state = VSR_HARD_NORMAL;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    hard.state = VSR_HARD_VIEW_CHANGE;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    hard.state = VSR_HARD_RECOVERING;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    mem_store_destroy(store);
}

/* Within an epoch the phase never goes back, and STEADY settles the role. */
static void test_phase_never_goes_back(void)
{
    struct mem_store *store = mem_store_create();
    const struct vsr_membership next = {1, members, 1, 0};
    struct vsr_epoch entered = {&next, &membership, 0, VSR_EPOCH_TRANSFERRING,
                                0};
    struct vsr_hard_state hard = hard_state(0);
    const struct vsr_change change = {VSR_STORE_HARD_STATE, 1, 0, &hard};
    struct vsr_store transaction = {2, &change, 1, 0};
    initialize(store);
    hard.epoch = &entered;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    transaction.sequence = 3;
    entered.phase = VSR_EPOCH_INSTALLED;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    transaction.sequence = 4;
    entered.phase = VSR_EPOCH_TRANSFERRING;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    entered.phase = VSR_EPOCH_STEADY;
    hard.role = VSR_MEMBER_WITNESS;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    transaction.sequence = 5;
    entered.phase = VSR_EPOCH_INSTALLED;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    entered.phase = VSR_EPOCH_STEADY;
    hard.role = VSR_MEMBER_FULL;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_CORRUPT);
    hard.role = VSR_MEMBER_WITNESS;
    CHECK(mem_store_submit(store, &transaction) == VSR_IO_OK);
    mem_store_destroy(store);
}

static void test_conflicting_client_result(void)
{
    struct mem_store *store = mem_store_create();
    const struct vsr_blob command = {0};
    const struct vsr_entry entry = {
        1, 0, 0, {{10, 20}, 1}, VSR_REQUEST_COMMAND, 0, &command};
    const struct vsr_hard_state hard = hard_state(1);
    struct vsr_client_record client = {{{10, 20}, 1}, 1, {{0}, 42, 0}};
    const struct vsr_change initial[] = {{VSR_STORE_APPEND, 1, 1, &entry},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard},
                                         {VSR_STORE_CLIENTS, 1, 0, &client}};
    const struct vsr_store second = {2, initial, 3, 0};
    const struct vsr_change clients = {VSR_STORE_CLIENTS, 1, 0, &client};
    const struct vsr_store third = {3, &clients, 1, 0};
    initialize(store);
    CHECK(mem_store_submit(store, &second) == VSR_IO_OK);
    client.result.code = 43;
    CHECK(mem_store_submit(store, &third) == VSR_IO_CORRUPT);
    CHECK(mem_store_readable(store) == 2);
    CHECK(mem_store_client(store, 2, client_id)->result.code == 42);
    client.result.code = 42;
    CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
    mem_store_destroy(store);
}

/* Only a witness restores a checkpoint whose snapshot it does not hold. */
static void test_remote_restore(uint32_t role)
{
    struct mem_store *store = mem_store_create();
    const struct vsr_blob command = {0};
    const struct vsr_entry entries[] = {
        {1, 0, 0, {{10, 20}, 1}, VSR_REQUEST_COMMAND, 0, &command},
        {2, 0, 0, {{10, 20}, 2}, VSR_REQUEST_COMMAND, 0, &command}};
    struct vsr_hard_state hard = hard_state(2);
    const struct vsr_change append[] = {{VSR_STORE_APPEND, 2, 1, entries},
                                        {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store second = {2, append, 2, 0};
    const struct vsr_checkpoint remote = {{99, 1}, 1, 0, &epoch, {0}};
    const struct vsr_change changes[] = {
        {VSR_STORE_RESTORE_CHECKPOINT, 1, 0, &remote},
        {VSR_STORE_HARD_STATE, 1, 0, &hard}};
    const struct vsr_store third = {3, changes, 2, 0};
    hard.role = role;
    initialize_as(store, role);
    CHECK(mem_store_submit(store, &second) == VSR_IO_OK);
    if (role != VSR_MEMBER_WITNESS) {
        CHECK(mem_store_submit(store, &third) == VSR_IO_CORRUPT);
        mem_store_destroy(store);
        return;
    }
    CHECK(mem_store_submit(store, &third) == VSR_IO_OK);
    CHECK(mem_store_recovered(store, 3)->hard.role == VSR_MEMBER_WITNESS);
    CHECK(mem_store_recovered(store, 3)->log_begin == 2);
    CHECK(mem_entry_equal(mem_store_entry(store, 3, 2), &entries[1]));
    mem_store_destroy(store);
}

enum { DURABLE = 2, READABLE = 7 };

/* Transaction n, from 2 on, appends op n - 1, commits op n - 2 and stores that
 * one's result, so that every revision differs in each of these. */
static int extend(struct mem_store *store, uint64_t n,
                  int (*take)(struct mem_store *, const struct vsr_store *))
{
    const struct vsr_blob command = {0};
    const struct vsr_entry entry = {
        n - 1, 0, 0, {client_id, n - 1}, VSR_REQUEST_COMMAND, 0, &command};
    const struct vsr_hard_state hard = hard_state(n - 2);
    const struct vsr_client_record client = {
        {client_id, n - 2}, n - 2, {{0}, (int32_t)n, 0}};
    const struct vsr_change changes[] = {{VSR_STORE_APPEND, 1, n - 1, &entry},
                                         {VSR_STORE_HARD_STATE, 1, 0, &hard},
                                         {VSR_STORE_CLIENTS, 1, 0, &client}};
    const struct vsr_store transaction = {n, changes, n == 2 ? 2 : 3, 0};
    return take(store, &transaction);
}

static void expect_revision(const struct mem_store *store, uint64_t n)
{
    const struct vsr_recovered *recovered = mem_store_recovered(store, n);
    const struct vsr_client_record *client =
        mem_store_client(store, n, client_id);
    CHECK(recovered != NULL && recovered->sequence == n);
    CHECK(recovered->log_begin == 1 && recovered->log_end == n);
    CHECK(recovered->hard.committed == (n < 2 ? 0 : n - 2));
    CHECK(recovered->clients_through == recovered->hard.committed);
    CHECK((client == NULL) == (n < 3));
    if (client != NULL) {
        CHECK(client->request.number == n - 2 && client->op == n - 2);
        CHECK(client->result.code == (int32_t)n);
    }
    for (uint64_t op = 1; op < n; op++)
        CHECK(mem_store_entry(store, n, op)->request.number == op);
    CHECK(mem_store_entry(store, n, n) == NULL);
}

/* What a restart reads, and whether the store finds revision n for others. */
static int load(const struct mem_store *store, uint32_t type, uint64_t n,
                uint64_t *sequence)
{
    const struct vsr_store_read read = {n, 0, 0, client_id, 8, type, 1};
    struct mem_graph *graph = mem_graph_create();
    struct vsr_loaded *loaded = NULL;
    const int result = mem_store_load(store, &read, graph, &loaded);
    if (result == VSR_IO_OK)
        *sequence = loaded->sequence;
    mem_graph_destroy(graph);
    return result;
}

/* Revisions up to READABLE, the first DURABLE synced, and transaction
 * READABLE + 2 waiting for the one before it. */
static struct mem_store *unflushed(void)
{
    struct mem_store *store = mem_store_create();
    initialize(store);
    for (uint64_t n = 2; n <= READABLE; n++)
        CHECK(extend(store, n, mem_store_submit) == VSR_IO_OK);
    CHECK(mem_store_sync(store, DURABLE) == VSR_IO_OK);
    CHECK(extend(store, READABLE + 1, mem_store_validate) == VSR_IO_OK);
    CHECK(extend(store, READABLE + 2, mem_store_validate) == VSR_IO_OK);
    CHECK(extend(store, READABLE + 2, mem_store_submit) == VSR_IO_OK);
    CHECK(mem_store_readable(store) == READABLE);
    return store;
}

/* The store ends at kept, and goes on from there as if it had never had more:
 * a projection or a waiting transaction that stayed would refuse one of the
 * next ones, or make more than one of them readable at once. */
static void expect_end(struct mem_store *store, uint64_t kept)
{
    uint64_t sequence = 0;
    CHECK(mem_store_readable(store) == kept);
    CHECK(mem_store_durable(store) == kept);
    expect_revision(store, kept);
    CHECK(load(store, VSR_LOAD_RECOVERY, 0, &sequence) == VSR_IO_OK);
    CHECK(sequence == kept);
    for (uint64_t n = kept + 1; n <= READABLE + 2; n++)
        CHECK(mem_store_recovered(store, n) == NULL);
    for (uint64_t n = kept + 1; n <= READABLE + 3; n++) {
        CHECK(extend(store, n, mem_store_validate) == VSR_IO_OK);
        CHECK(extend(store, n, mem_store_submit) == VSR_IO_OK);
        CHECK(mem_store_readable(store) == n);
        CHECK(mem_store_durable(store) == kept);
        expect_revision(store, n);
    }
}

static void test_crash_keeps(uint64_t kept)
{
    struct mem_store *store = unflushed();
    mem_store_crash_keep(store, kept);
    for (uint64_t n = 1; n <= kept; n++)
        expect_revision(store, n);
    expect_end(store, kept);
    mem_store_destroy(store);
    /* Keeping no more than was synced is the crash that names no revision. */
    if (kept == DURABLE) {
        store = unflushed();
        mem_store_crash(store);
        expect_end(store, DURABLE);
        mem_store_destroy(store);
    }
}

/* A reclaim takes the revisions below it from every reader, but not from a
 * crash of a store that was told to keep them. */
static void test_crash_keeps_reclaimed(uint64_t kept)
{
    struct mem_store *store = unflushed();
    uint64_t sequence = 0;
    mem_store_keep_unflushed(store);
    mem_store_reclaim(store, READABLE);
    for (uint64_t n = 1; n < READABLE; n++) {
        if (n == DURABLE)
            continue;
        CHECK(mem_store_recovered(store, n) == NULL);
        CHECK(mem_store_entry(store, n, 1) == NULL);
        CHECK(mem_store_client(store, n, client_id) == NULL);
        CHECK(load(store, VSR_LOAD_CLIENT, n, &sequence) == VSR_IO_NOT_FOUND);
    }
    expect_revision(store, READABLE);
    mem_store_crash_keep(store, kept);
    for (uint64_t n = DURABLE + 1; n < kept; n++)
        CHECK(mem_store_recovered(store, n) == NULL);
    expect_end(store, kept);
    /* The store goes on keeping, and a sync below the readable revision moves
     * what a crash leaves. */
    mem_store_reclaim(store, READABLE + 3);
    if (kept < READABLE) {
        CHECK(mem_store_sync(store, READABLE) == VSR_IO_OK);
        CHECK(mem_store_recovered(store, READABLE) == NULL);
        mem_store_crash(store);
        expect_end(store, READABLE);
    }
    mem_store_destroy(store);
}

/* Whether the crash aborts on a CHECK of this text, in a child process. */
static void expect_refusal(struct mem_store *store, uint64_t kept,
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
        mem_store_crash_keep(store, kept);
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

static void test_crash_refuses(void)
{
    struct mem_store *store = unflushed();
    expect_refusal(store, DURABLE - 1, "sequence >= store->durable");
    expect_refusal(store, READABLE + 1, "sequence <= store->readable");
    /* Nor does a crash find a revision that a reclaim has freed. */
    mem_store_reclaim(store, READABLE);
    expect_refusal(store, 5, "!= NULL");
    mem_store_destroy(store);
}

int main(void)
{
    test_graph_copy();
    test_blob_segmentation();
    test_transaction_frontiers();
    test_atomicity_and_indexes();
    test_checkpoint_restore_suffix();
    test_restore_bases();
    test_restore_guards();
    test_storage_rejects_regressions();
    test_restart_hard_state();
    test_recovery_lowers_view();
    test_phase_never_goes_back();
    test_conflicting_client_result();
    test_remote_restore(VSR_MEMBER_FULL);
    test_remote_restore(VSR_MEMBER_WITNESS);
    for (uint64_t kept = DURABLE; kept <= READABLE; kept++) {
        test_crash_keeps(kept);
        test_crash_keeps_reclaimed(kept);
    }
    test_crash_refuses();
    return 0;
}
