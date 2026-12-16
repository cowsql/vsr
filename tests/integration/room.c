#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* ROOM and CLIENT_ROOM (include/vsr.h, docs/design/decisions/
 * host-reports-room): the core takes no entry its store has no room for and
 * answers LIMIT to a new client its client table has no place for. The test
 * keeps its own count, from the STOREs it completes, of the entries that
 * reached each store, and checks on every one that the store's commitment
 * stays within its log. */

enum { NODES = 3, TICK = 5, VIEW_TIMEOUT = 50, BATCH_DELAY = 3 };

struct fixture {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t appended[NODES]; /* Entries of completed STOREs. */
    uint32_t truncates[NODES];
    uint32_t fetches[NODES];  /* GET_STATE and GET_LOG a member sent. */
    uint64_t prepared[NODES]; /* Highest PREPARE_OK delivered from it. */
    uint32_t largest;         /* Most entries in one PREPARE delivered. */
    uint64_t hold;            /* Bit per vsr_op_type withheld everywhere. */
    uint64_t isolated;        /* Bit per replica cut off, clock included. */
    uint32_t withheld_message;
    uint32_t count;
    uint64_t now;
    uint64_t route;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(node), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static bool isolated(const struct fixture *f, uint64_t replica)
{
    return (f->isolated & (UINT64_C(1) << replica)) != 0;
}

static const struct vsr_recovered *stored(struct mem_node *node)
{
    const struct mem_store *store = mem_node_store(node);
    return mem_store_recovered(store, mem_store_readable(store));
}

static bool complete(struct fixture *f, uint32_t i, size_t index)
{
    struct mem_node *node = f->nodes[i];
    const struct vsr_op *op = mem_node_effect(node, index);
    uint64_t appended = 0;
    uint32_t truncates = 0;
    if ((f->hold & (UINT64_C(1) << op->type)) != 0)
        return false;
    const bool store = op->type == VSR_OP_STORE;
    if (store) {
        const struct vsr_store *transaction = op->data;
        for (uint32_t j = 0; j < transaction->count; j++) {
            if (transaction->changes[j].type == VSR_STORE_APPEND)
                appended += transaction->changes[j].count;
            truncates += transaction->changes[j].type == VSR_STORE_TRUNCATE;
        }
    }
    if (!mem_node_complete(node, index, VSR_IO_OK))
        return false;
    f->appended[i] += appended;
    f->truncates[i] += truncates;
    if (store)
        CHECK(stored(node)->hard.committed < stored(node)->log_end);
    return true;
}

static void observe(struct fixture *f, const struct vsr_message *message)
{
    const size_t from = (size_t)message->from - 1;
    if (message->type == VSR_MSG_GET_STATE || message->type == VSR_MSG_GET_LOG)
        f->fetches[from]++;
    if (message->type == VSR_MSG_PREPARE_OK &&
        message->number > f->prepared[from])
        f->prepared[from] = message->number;
    if (message->type == VSR_MSG_PREPARE) {
        const struct vsr_prepare *prepare = message->body;
        if (prepare->batch.count > f->largest)
            f->largest = prepare->batch.count;
    }
}

/* Runs until idle; nothing advances logical time here. */
static void drive(struct fixture *f)
{
    for (unsigned turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < f->count; i++) {
            const struct mem_step step = mem_node_event(f->nodes[i], NULL);
            CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            progress |=
                step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0;
            for (size_t j = 0; j < mem_node_effects(f->nodes[i]); j++)
                if (complete(f, i, j)) {
                    progress = true;
                    break;
                }
        }
        for (size_t i = 0; i < mem_cluster_messages(f->cluster); i++) {
            uint64_t to;
            const struct vsr_message *message =
                mem_cluster_message(f->cluster, i, &to);
            if (message->type == f->withheld_message)
                continue;
            if (isolated(f, message->from) || isolated(f, to)) {
                mem_cluster_drop(f->cluster, i);
                progress = true;
                break;
            }
            observe(f, message);
            if (mem_cluster_deliver(f->cluster, i)) {
                progress = true;
                break;
            }
        }
        mem_cluster_check(f->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(struct fixture *f, uint64_t elapsed)
{
    f->now += elapsed;
    for (uint32_t i = 0; i < f->count; i++)
        if (!isolated(f, i + 1))
            CHECK(mem_node_time(f->nodes[i], f->now).consumed == 1);
    drive(f);
}

static void ticks(struct fixture *f, unsigned count)
{
    for (unsigned i = 0; i < count; i++)
        tick(f, TICK);
}

static struct fixture create(uint32_t count, uint32_t durability,
                             uint64_t batch_delay)
{
    struct fixture f = {.cluster = mem_cluster_create(),
                        .count = count,
                        .withheld_message = UINT32_MAX};
    struct vsr_member members[NODES];
    const struct vsr_membership group = {0, members, count, count / 2};
    for (uint32_t i = 0; i < count; i++)
        members[i] = (struct vsr_member){i + 1, VSR_MEMBER_FULL, 0};
    for (uint32_t i = 0; i < count; i++) {
        struct vsr_options options = mem_options(i + 1, &group);
        options.durability = durability;
        options.batch_delay_ns = batch_delay;
        CHECK(options.view_timeout_ns == VIEW_TIMEOUT);
        f.nodes[i] = mem_cluster_add(f.cluster, &options);
        CHECK(mem_node_time(f.nodes[i], 0).consumed == 1);
    }
    drive(&f);
    for (uint32_t i = 0; i < count; i++)
        CHECK(status(f.nodes[i]).state == VSR_STATE_NORMAL);
    CHECK(status(f.nodes[0]).primary == 1);
    return f;
}

static void room(struct mem_node *node, uint64_t entries)
{
    CHECK(mem_node_room(node, entries).consumed == 1);
}

static void client_room(struct mem_node *node, uint64_t clients)
{
    CHECK(mem_node_client_room(node, clients).consumed == 1);
}

static uint64_t submit(struct fixture *f, struct mem_node *node,
                       const struct vsr_request *request)
{
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++f->route, request,
                                    1};
    CHECK(mem_node_event(node, &event).consumed == 1);
    return f->route;
}

static uint64_t command(struct fixture *f, struct mem_node *node,
                        uint64_t client, uint64_t number)
{
    const unsigned char byte = (unsigned char)client;
    const struct vsr_span span = {&byte, 1};
    const struct vsr_blob body = {&span, 1, 1, 0};
    const struct vsr_request request = {{{7, client}, number},
                                        status(node).epoch,
                                        VSR_REQUEST_COMMAND,
                                        0,
                                        &body};
    return submit(f, node, &request);
}

static uint64_t query(struct fixture *f, struct mem_node *node, uint64_t client)
{
    const struct vsr_id id = {7, client};
    const struct vsr_event event = {VSR_EVENT_CLIENT_QUERY, 0, ++f->route, &id,
                                    1};
    CHECK(mem_node_event(node, &event).consumed == 1);
    return f->route;
}

static void read_barrier(struct mem_node *node, uint64_t cookie,
                         uint32_t consistency)
{
    const struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE, consistency,
                                             0};
    const struct vsr_event event = {VSR_EVENT_READ, 0, cookie, &barrier, 1};
    CHECK(mem_node_event(node, &event).consumed == 1);
}

static bool fenced(const struct mem_node *node, uint64_t cookie)
{
    for (size_t i = 0; i < mem_node_reads(node); i++)
        if (mem_node_read(node, i)->cookie == cookie)
            return true;
    return false;
}

/* The status of the reply on a route, or UINT32_MAX while there is none. */
static uint32_t answer(const struct mem_node *node, uint64_t route)
{
    for (size_t i = 0; i < mem_node_replies(node); i++) {
        uint64_t found;
        const struct vsr_reply *reply = mem_node_reply(node, i, &found);
        if (found == route)
            return reply->status;
    }
    return UINT32_MAX;
}

static uint32_t answered(const struct mem_node *node, uint64_t first,
                         uint64_t last, uint32_t expected)
{
    uint32_t count = 0;
    for (uint64_t route = first; route <= last; route++)
        count += answer(node, route) == expected;
    return count;
}

/* A member that ran out of room has trimmed its log behind a checkpoint. */
static void logs_equal(const struct fixture *f, uint64_t last)
{
    uint64_t begin = 1;
    for (uint32_t i = 0; i < f->count; i++)
        if (stored(f->nodes[i])->log_begin > begin)
            begin = stored(f->nodes[i])->log_begin;
    for (uint32_t i = 0; i < f->count; i++) {
        const struct mem_store *store = mem_node_store(f->nodes[i]);
        const struct mem_store *first = mem_node_store(f->nodes[0]);
        CHECK(stored(f->nodes[i])->log_end == last + 1);
        for (uint64_t op = begin; op <= last; op++)
            CHECK(mem_entry_equal(
                mem_store_entry(store, mem_store_readable(store), op),
                mem_store_entry(first, mem_store_readable(first), op)));
    }
}

/* Without room a primary stores nothing, whatever waits, and goes on
 * answering what needs no entry. Each number is taken exactly. */
static void primary_waits(uint32_t durability)
{
    struct fixture f = create(NODES, durability, 0);
    struct mem_node *node = f.nodes[0];
    const uint64_t done = command(&f, node, 1, 1);
    drive(&f);
    CHECK(answer(node, done) == VSR_REPLY_OK && f.appended[0] == 1);
    room(node, 0);
    const uint64_t first = f.route + 1;
    for (uint64_t client = 2; client <= 7; client++)
        (void)command(&f, node, client, 1);
    const uint64_t last = f.route;
    drive(&f);
    const uint64_t retry = command(&f, node, 1, 1);
    const uint64_t known = query(&f, node, 1);
    const uint64_t waiting = query(&f, node, 2);
    read_barrier(node, 1, VSR_READ_CAUSAL);
    /* Longer than any retry, heartbeat and view timeout. */
    ticks(&f, 20);
    CHECK(f.appended[0] == 1 && stored(node)->log_end == 2);
    CHECK(answered(node, first, last, UINT32_MAX) == 6);
    CHECK(answer(node, retry) == VSR_REPLY_OK);
    CHECK(answer(node, known) == VSR_REPLY_CLIENT_STATE);
    CHECK(answer(node, waiting) == VSR_REPLY_CLIENT_UNKNOWN);
    CHECK(fenced(node, 1));
    CHECK(status(node).state == VSR_STATE_NORMAL && status(node).view == 0);
    room(node, 3);
    ticks(&f, 4);
    CHECK(f.appended[0] == 4 && stored(node)->log_end == 5);
    CHECK(answered(node, first, last, VSR_REPLY_OK) == 3);
    CHECK(answered(node, first, last, UINT32_MAX) == 3);
    room(node, 100);
    ticks(&f, 4);
    CHECK(f.appended[0] == 7);
    CHECK(answered(node, first, last, VSR_REPLY_OK) == 6);
    logs_equal(&f, 7);
    mem_cluster_destroy(f.cluster);
}

/* The no-op that establishes a view for linearizable reads is an entry like
 * any other: the read waits for it. */
static void noop_waits(uint32_t durability)
{
    struct fixture f = create(NODES, durability, 0);
    struct mem_node *node = f.nodes[0];
    room(node, 0);
    read_barrier(node, 1, VSR_READ_LINEARIZABLE);
    read_barrier(node, 2, VSR_READ_CAUSAL);
    ticks(&f, 20);
    CHECK(f.appended[0] == 0 && !fenced(node, 1) && fenced(node, 2));
    room(node, 1);
    ticks(&f, 4);
    CHECK(f.appended[0] == 1 && fenced(node, 1));
    /* It took the one place there was. */
    const uint64_t route = command(&f, node, 1, 1);
    ticks(&f, 4);
    CHECK(f.appended[0] == 1 && answer(node, route) == UINT32_MAX);
    mem_cluster_destroy(f.cluster);
}

/* A backup takes and acknowledges the part of a PREPARE that fits. While the
 * primary sends the rest again it stays in its view, and it never learns a
 * commitment its log doesn't reach, from a PREPARE or from a COMMIT. */
static void backup_takes_part(uint32_t durability)
{
    struct fixture f = create(NODES, durability, BATCH_DELAY);
    struct mem_node *primary = f.nodes[0], *backup = f.nodes[1];
    room(backup, 2);
    f.isolated = UINT64_C(1) << 3;
    const uint64_t first = f.route + 1;
    for (uint64_t client = 1; client <= 5; client++)
        (void)command(&f, primary, client, 1);
    drive(&f);
    CHECK(f.appended[0] == 0);
    tick(&f, TICK);
    CHECK(f.largest == 5 && f.appended[0] == 5);
    CHECK(f.appended[1] == 2 && f.prepared[1] == 2);
    ticks(&f, 4);
    /* Its acknowledgment makes the quorum for the two, and no more. */
    CHECK(status(primary).committed == 2 && status(backup).applied == 2);
    /* The third member commits the rest with the primary. */
    f.isolated = 0;
    ticks(&f, 30);
    CHECK(status(primary).committed == 5 && status(f.nodes[2]).applied == 5);
    CHECK(answered(primary, first, f.route, VSR_REPLY_OK) == 5);
    CHECK(f.appended[1] == 2 && stored(backup)->log_end == 3);
    CHECK(status(backup).committed == 2 && status(backup).applied == 2);
    CHECK(status(backup).state == VSR_STATE_NORMAL && status(backup).view == 0);
    room(backup, 100);
    ticks(&f, 4);
    CHECK(f.appended[1] == 5 && status(backup).applied == 5);
    CHECK(f.fetches[1] == 0); /* The PREPARE brought them, no transfer. */
    logs_equal(&f, 5);
    mem_cluster_destroy(f.cluster);
}

/* A PREPARE that follows entries a backup dropped doesn't show it a gap. */
static void backup_drops_next(void)
{
    struct fixture f = create(NODES, VSR_DURABLE, 0);
    room(f.nodes[1], 1);
    for (uint64_t client = 1; client <= 4; client++) {
        (void)command(&f, f.nodes[0], client, 1);
        drive(&f);
    }
    CHECK(status(f.nodes[0]).committed == 4 && f.appended[1] == 1);
    ticks(&f, 20);
    CHECK(f.appended[1] == 1 && f.fetches[1] == 0);
    CHECK(status(f.nodes[1]).state == VSR_STATE_NORMAL);
    room(f.nodes[1], 100);
    ticks(&f, 4);
    CHECK(f.fetches[1] == 0);
    logs_equal(&f, 4);
    mem_cluster_destroy(f.cluster);
}

/* A primary that trimmed the entries a backup dropped sends them no more. The
 * backup waits for at most a view timeout and then catches up: it must, since
 * a newer checkpoint is what empties its log. */
static void trimmed_rest(void)
{
    struct fixture f = create(NODES, VSR_DURABLE, 0);
    room(f.nodes[1], 1);
    for (uint64_t client = 1; client <= 4; client++)
        (void)command(&f, f.nodes[0], client, 1);
    ticks(&f, 4);
    CHECK(status(f.nodes[0]).applied == 4 && f.appended[1] == 1);
    const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
    CHECK(mem_node_event(f.nodes[0], &hint).consumed == 1);
    drive(&f);
    CHECK(status(f.nodes[0]).checkpoint_op == 4);
    CHECK(stored(f.nodes[0])->log_begin == 5);
    ticks(&f, VIEW_TIMEOUT / TICK + 4);
    CHECK(f.fetches[1] != 0 && f.appended[1] == 1);
    CHECK(status(f.nodes[1]).applied == 4 && status(f.nodes[1]).view == 0);
    CHECK(status(f.nodes[1]).state == VSR_STATE_NORMAL);
    mem_cluster_destroy(f.cluster);
}

/* A number counts beyond the STOREs emitted, so the core subtracts what it
 * accepted and still holds back, when the event comes and afterwards. */
static void accepted_entries_count(void)
{
    struct fixture f = create(1, VSR_DURABLE, BATCH_DELAY);
    struct mem_node *node = f.nodes[0];
    room(node, 4);
    const uint64_t first = f.route + 1;
    for (uint64_t client = 1; client <= 3; client++)
        (void)command(&f, node, client, 1);
    drive(&f);
    CHECK(f.appended[0] == 0);
    room(node, 4);
    for (uint64_t client = 4; client <= 6; client++)
        (void)command(&f, node, client, 1);
    drive(&f);
    CHECK(f.appended[0] == 0);
    ticks(&f, 4);
    CHECK(f.appended[0] == 4);
    CHECK(answered(node, first, f.route, VSR_REPLY_OK) == 4);
    /* Entries accepted before a smaller number are still stored. */
    room(node, 1);
    drive(&f);
    room(node, 0);
    ticks(&f, 4);
    CHECK(f.appended[0] == 5);
    CHECK(answered(node, first, f.route, VSR_REPLY_OK) == 5);
    mem_cluster_destroy(f.cluster);
}

/* Entries a TRUNCATE removes give no room back: only the host's next number
 * does. A deposed primary that used its room and lost its entries takes none
 * from the next primary. */
static void truncate_gives_nothing_back(uint32_t durability)
{
    struct fixture f = create(NODES, durability, 0);
    struct mem_node *old = f.nodes[0], *next = f.nodes[1];
    room(old, 3);
    f.isolated = UINT64_C(1) << 1;
    for (uint64_t client = 1; client <= 3; client++)
        (void)command(&f, old, client, 1);
    drive(&f);
    CHECK(f.appended[0] == 3 && status(old).committed == 0);
    ticks(&f, 2 * VIEW_TIMEOUT / TICK);
    CHECK(status(next).state == VSR_STATE_NORMAL && status(next).primary == 2);
    f.isolated = 0;
    ticks(&f, VIEW_TIMEOUT / TICK);
    CHECK(status(old).view == 1 && status(old).state == VSR_STATE_NORMAL);
    CHECK(f.truncates[0] == 1 && stored(old)->log_end == 1);
    const uint64_t route = command(&f, next, 4, 1);
    ticks(&f, 4);
    CHECK(answer(next, route) == VSR_REPLY_OK);
    CHECK(f.appended[0] == 3 && stored(old)->log_end == 1);
    room(old, 1);
    ticks(&f, 4);
    CHECK(f.appended[0] == 4);
    logs_equal(&f, 1);
    mem_cluster_destroy(f.cluster);
}

/* The entries that a transfer stores use room like any others. */
static void transfer_counts(void)
{
    struct fixture f = create(NODES, VSR_DURABLE, 0);
    struct mem_node *lagging = f.nodes[2];
    room(lagging, 3);
    f.isolated = UINT64_C(1) << 3;
    (void)command(&f, f.nodes[0], 1, 1);
    (void)command(&f, f.nodes[0], 2, 1);
    drive(&f);
    /* A COMMIT past its log, before any PREPARE, starts a catch-up. */
    f.isolated = 0;
    f.withheld_message = VSR_MSG_PREPARE;
    ticks(&f, 4);
    CHECK(f.fetches[2] != 0 && f.appended[2] == 2);
    CHECK(status(lagging).state == VSR_STATE_NORMAL);
    f.withheld_message = UINT32_MAX;
    ticks(&f, 4);
    (void)command(&f, f.nodes[0], 3, 1);
    (void)command(&f, f.nodes[0], 4, 1);
    ticks(&f, 4);
    CHECK(status(f.nodes[0]).committed == 4);
    CHECK(f.appended[2] == 3 && stored(lagging)->log_end == 4);
    mem_cluster_destroy(f.cluster);
}

/* The last place goes to one of two new clients, whether the first one's entry
 * is still held back or stored when the second is decided. Clients the store
 * knows need none. */
static void last_place(uint64_t batch_delay)
{
    struct fixture f = create(1, VSR_DURABLE, batch_delay);
    struct mem_node *node = f.nodes[0];
    client_room(node, 1);
    const uint64_t first = command(&f, node, 1, 1);
    (void)command(&f, node, 2, 1);
    drive(&f);
    ticks(&f, 2);
    CHECK(answered(node, first, f.route, VSR_REPLY_OK) == 1);
    CHECK(answered(node, first, f.route, VSR_REPLY_LIMIT) == 1);
    CHECK(f.appended[0] == 1);
    const uint64_t served = answer(node, first) == VSR_REPLY_OK ? 1 : 2;
    client_room(node, 0);
    const uint64_t retry = command(&f, node, served, 1);
    drive(&f);
    const uint64_t again = command(&f, node, served, 2);
    const uint64_t refused = command(&f, node, 3, 1);
    const uint64_t unknown = query(&f, node, 3);
    drive(&f);
    ticks(&f, 2);
    CHECK(answer(node, retry) == VSR_REPLY_OK);
    CHECK(answer(node, again) == VSR_REPLY_OK);
    CHECK(answer(node, refused) == VSR_REPLY_LIMIT);
    CHECK(answer(node, unknown) == VSR_REPLY_CLIENT_UNKNOWN);
    CHECK(f.appended[0] == 2);
    mem_cluster_destroy(f.cluster);
}

static void countdown(void)
{
    struct fixture f = create(1, VSR_DURABLE, BATCH_DELAY);
    struct mem_node *node = f.nodes[0];
    client_room(node, 3);
    uint64_t route = command(&f, node, 1, 1);
    ticks(&f, 2);
    CHECK(answer(node, route) == VSR_REPLY_OK);
    /* An entry of a client the store knows uses no place. */
    route = command(&f, node, 1, 2);
    ticks(&f, 2);
    CHECK(answer(node, route) == VSR_REPLY_OK && f.appended[0] == 2);
    /* One stored and one held back count against the same number. */
    const uint64_t held = command(&f, node, 2, 1);
    drive(&f);
    route = command(&f, node, 3, 1);
    drive(&f);
    const uint64_t refused = command(&f, node, 4, 1);
    drive(&f);
    CHECK(answer(node, refused) == VSR_REPLY_LIMIT);
    /* The held ones are subtracted from a later number too. */
    client_room(node, 3);
    const uint64_t fits = command(&f, node, 5, 1);
    const uint64_t over = command(&f, node, 6, 1);
    ticks(&f, 2);
    CHECK(answer(node, held) == VSR_REPLY_OK);
    CHECK(answer(node, route) == VSR_REPLY_OK);
    CHECK(answer(node, fits) == VSR_REPLY_OK);
    CHECK(answer(node, over) == VSR_REPLY_LIMIT);
    mem_cluster_destroy(f.cluster);
}

/* A client whose request the log retains is known to it, even after a restart
 * that forgot the route. */
static void retained_request(void)
{
    struct fixture f = create(NODES, VSR_DURABLE, 0);
    struct mem_node *node = f.nodes[0];
    f.withheld_message = VSR_MSG_PREPARE_OK;
    (void)command(&f, node, 1, 1);
    drive(&f);
    CHECK(f.appended[0] == 1 && status(node).committed == 0);
    mem_node_crash(node);
    CHECK(mem_node_restart(node, (struct vsr_id){1, 2}) == VSR_OK);
    client_room(node, 0);
    CHECK(mem_node_time(node, f.now).consumed == 1);
    drive(&f);
    const uint64_t known = command(&f, node, 1, 1);
    const uint64_t fresh = command(&f, node, 2, 1);
    drive(&f);
    CHECK(answer(node, known) == UINT32_MAX);
    CHECK(answer(node, fresh) == VSR_REPLY_LIMIT);
    f.withheld_message = UINT32_MAX;
    ticks(&f, 4);
    CHECK(answer(node, known) == VSR_REPLY_OK);
    mem_cluster_destroy(f.cluster);
}

static uint64_t reconfigure(struct fixture *f, struct mem_node *node,
                            uint64_t client)
{
    const struct vsr_member members[] = {{1, VSR_MEMBER_FULL, 0},
                                         {2, VSR_MEMBER_FULL, 0},
                                         {3, VSR_MEMBER_FULL, 0}};
    const struct vsr_membership next = {1, members, 3, 1};
    const struct vsr_request request = {
        {{7, client}, 1}, 0, VSR_REQUEST_RECONFIGURE, 0, &next};
    return submit(f, node, &request);
}

/* A refusal of another kind uses no place, and the limit holds for a control
 * request as for a command. */
static void refusals_take_nothing(void)
{
    struct fixture f = create(NODES, VSR_DURABLE, 0);
    struct mem_node *node = f.nodes[0], *next = f.nodes[1];
    client_room(node, 0);
    const struct vsr_check_epoch target = {0};
    const struct vsr_request check = {
        {{7, 1}, 1}, 0, VSR_REQUEST_CHECK_EPOCH, 0, &target};
    uint64_t route = submit(&f, node, &check);
    drive(&f);
    CHECK(answer(node, route) == VSR_REPLY_LIMIT);
    route = reconfigure(&f, node, 1);
    drive(&f);
    CHECK(answer(node, route) == VSR_REPLY_LIMIT && status(node).epoch == 0);
    client_room(node, 2);
    client_room(next, 1);
    f.withheld_message = VSR_MSG_PREPARE_OK;
    const uint64_t boundary = reconfigure(&f, node, 1);
    drive(&f);
    const uint64_t busy = command(&f, node, 2, 1);
    const uint64_t redirected = command(&f, next, 2, 1);
    drive(&f);
    CHECK(answer(node, busy) == VSR_REPLY_BUSY);
    CHECK(answer(next, redirected) == VSR_REPLY_NOT_PRIMARY);
    f.withheld_message = UINT32_MAX;
    ticks(&f, 4);
    CHECK(answer(node, boundary) == VSR_REPLY_OK && status(node).epoch == 1);
    route = command(&f, node, 2, 1);
    drive(&f);
    CHECK(answer(node, route) == VSR_REPLY_OK);
    route = command(&f, node, 3, 1);
    drive(&f);
    CHECK(answer(node, route) == VSR_REPLY_LIMIT);
    /* The backup's one place is still there when it leads. */
    f.isolated = UINT64_C(1) << 1;
    ticks(&f, 2 * VIEW_TIMEOUT / TICK);
    CHECK(status(next).state == VSR_STATE_NORMAL && status(next).primary == 2);
    route = command(&f, next, 4, 1);
    drive(&f);
    CHECK(answer(next, route) == VSR_REPLY_OK);
    route = command(&f, next, 5, 1);
    drive(&f);
    CHECK(answer(next, route) == VSR_REPLY_LIMIT);
    mem_cluster_destroy(f.cluster);
}

static void both_accepted(struct mem_node *node, uint32_t state)
{
    CHECK(status(node).state == state);
    for (uint64_t number = 0; number < 2; number++) {
        struct mem_step step = mem_node_room(node, number);
        CHECK(step.result == VSR_OK && step.consumed == 1 && step.emitted == 0);
        step = mem_node_client_room(node, number);
        CHECK(step.result == VSR_OK && step.consumed == 1 && step.emitted == 0);
    }
    CHECK(status(node).state == state);
}

/* Both events are accepted in every state. Before boot they already count, and
 * once the core stops they do nothing. */
static void every_state(void)
{
    struct mem_cluster *cluster = mem_cluster_create();
    const struct vsr_member member = {1, VSR_MEMBER_FULL, 0};
    const struct vsr_membership group = {0, &member, 1, 0};
    const struct vsr_options options = mem_options(1, &group);
    struct fixture f = {
        .cluster = cluster, .count = 1, .withheld_message = UINT32_MAX};
    struct mem_node *node = f.nodes[0] = mem_cluster_add(cluster, &options);
    (void)mem_node_event(node, NULL); /* Emits the boot's LOAD. */
    both_accepted(node, VSR_STATE_STARTING);
    CHECK(mem_node_time(node, 0).consumed == 1);
    drive(&f);
    const uint64_t first = command(&f, node, 1, 1);
    drive(&f);
    const uint64_t second = command(&f, node, 1, 2);
    drive(&f);
    CHECK(answer(node, first) == VSR_REPLY_OK && f.appended[0] == 1);
    CHECK(answer(node, second) == UINT32_MAX);
    room(node, 1);
    drive(&f);
    CHECK(answer(node, second) == VSR_REPLY_OK && f.appended[0] == 2);
    both_accepted(node, VSR_STATE_NORMAL);
    room(node, 0);
    (void)command(&f, node, 1, 3);
    for (unsigned i = 0; i < 100 && mem_node_effects(node) == 0; i++)
        (void)mem_node_event(node, NULL);
    CHECK(mem_node_effects(node) != 0);
    const struct vsr_event stop = {VSR_EVENT_STOP, 0, 0, NULL, 0};
    CHECK(mem_node_event(node, &stop).consumed == 1);
    while (mem_node_event(node, NULL).emitted != 0)
        continue;
    both_accepted(node, VSR_STATE_STOPPING);
    drive(&f);
    both_accepted(node, VSR_STATE_STOPPED);
    CHECK(f.appended[0] == 2);
    mem_cluster_destroy(cluster);
}

int main(void)
{
    for (uint32_t durability = 0; durability < 2; durability++) {
        primary_waits(durability);
        noop_waits(durability);
        backup_takes_part(durability);
        truncate_gives_nothing_back(durability);
    }
    backup_drops_next();
    trimmed_rest();
    accepted_entries_count();
    transfer_counts();
    last_place(0);
    last_place(BATCH_DELAY);
    countdown();
    retained_request();
    refusals_take_nothing();
    every_state();
    return 0;
}
