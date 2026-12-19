#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* From the replicated-mode handoff rules in docs/protocol-restart.md, "An
 * outage in the middle of a membership change". At each step of an overlapping
 * and a disjoint handoff, cut power to every replica and lose the in-flight
 * messages. Try the durable prefixes and a mix of prefixes that the medium
 * could have kept on its own. The handoff can finish without a group restart
 * round if a disk knows the committed boundary and no more than f new members
 * start from INSTALLED or STEADY records.
 *
 * The partial schedule leaves just one installed member with the boundary. It
 * must serve that prefix while RECOVERING, without the help of old donors or
 * endorsing a tail it stored before the outage. */

enum { MEMBERS = 3, NODES = 6, BOUNDARY = 2, MAX_STEPS = 10000 };
static const struct vsr_member members[NODES] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_FULL, 0},
    {4, VSR_MEMBER_FULL, 0}, {5, VSR_MEMBER_FULL, 0}, {6, VSR_MEMBER_FULL, 0}};
static const struct vsr_member shared[] = {
    {1, VSR_MEMBER_FULL, 0}, {2, VSR_MEMBER_FULL, 0}, {3, VSR_MEMBER_WITNESS, 0}};
static const struct vsr_membership seed = {0, members, MEMBERS, 1};
static const struct vsr_membership overlap = {1, shared, MEMBERS, 1};
static const struct vsr_membership disjoint = {1, members + MEMBERS, MEMBERS, 1};

enum network { OPEN, PIN_INSTALL, PIN_DONOR };

struct world {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES + 1]; /* By replica ID. */
    const struct vsr_membership *next;
    enum network network;
    uint64_t now;
    uint64_t clocked; /* Next replica to tick when the scheduler is idle. */
    uint64_t executed[NODES + 1]; /* Effect awaiting completion, or 0. */
    bool partial_seen;
    bool hold_full_sync;
};

static bool in_group(const struct vsr_membership *group, uint64_t id)
{
    for (uint32_t i = 0; i < group->count; i++)
        if (group->members[i].id == id)
            return true;
    return false;
}

static struct vsr_status status(const struct world *w, uint64_t id)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(w->nodes[id]), &s);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static uint64_t frontier(const struct mem_store *store, bool readable)
{
    return readable ? mem_store_readable(store) : mem_store_durable(store);
}

static bool knows_boundary(const struct world *w, uint64_t id, uint64_t seq)
{
    const struct mem_store *store = mem_node_store(w->nodes[id]);
    const struct vsr_recovered *record = mem_store_recovered(store, seq);
    return record != NULL && record->hard.committed >= BOUNDARY &&
           record->hard.epoch->current->epoch == w->next->epoch &&
           record->hard.epoch->boundary == BOUNDARY;
}

static bool installed(const struct world *w, uint64_t id, uint64_t seq)
{
    const struct vsr_recovered *record =
        mem_store_recovered(mem_node_store(w->nodes[id]), seq);
    return in_group(w->next, id) && record != NULL &&
           record->hard.epoch->current->epoch == w->next->epoch &&
           record->hard.epoch->phase != VSR_EPOCH_TRANSFERRING;
}

static void check_send(const struct world *w, const struct vsr_message *m)
{
    if (m->epoch != w->next->epoch)
        return;
    const uint64_t durable =
        mem_store_durable(mem_node_store(w->nodes[m->from]));
    switch (m->type) {
    case VSR_MSG_START_EPOCH:
    case VSR_MSG_NEW_EPOCH:
        CHECK(knows_boundary(w, m->from, durable));
        break;
    case VSR_MSG_EPOCH_STARTED:
    case VSR_MSG_START_VIEW_CHANGE:
    case VSR_MSG_DO_VIEW_CHANGE:
    case VSR_MSG_START_VIEW:
    case VSR_MSG_PREPARE:
    case VSR_MSG_PREPARE_OK:
    case VSR_MSG_COMMIT:
    case VSR_MSG_RECOVERY_RESPONSE:
        CHECK(installed(w, m->from, durable));
        CHECK(knows_boundary(w, m->from, durable));
        break;
    default:
        break;
    }
}

static void check(const struct world *w)
{
    mem_cluster_check(w->cluster);
    for (uint64_t id = 1; id <= NODES; id++) {
        struct mem_node *node = w->nodes[id];
        if (node == NULL)
            continue;
        (void)status(w, id);
        /* Check when a SEND is emitted, not just when it reaches the wire:
         * the disk might have synced in between. */
        for (size_t j = 0; j < mem_node_effects(node); j++) {
            const struct vsr_op *op = mem_node_effect(node, j);
            if (op->type == VSR_OP_SEND)
                check_send(w, op->data);
        }
    }
}

static bool deliver(struct world *w, size_t index)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(w->cluster, index, &to);
    if (w->nodes[to] == NULL ||
        (w->network == PIN_INSTALL &&
         ((m->epoch == 1 && m->type != VSR_MSG_START_EPOCH &&
           m->type != VSR_MSG_NEW_EPOCH) ||
          (m->epoch == 0 && m->type == VSR_MSG_COMMIT &&
           m->number >= BOUNDARY))) ||
        (w->network == PIN_DONOR &&
         (!in_group(w->next, m->from) || !in_group(w->next, to)))) {
        mem_cluster_drop(w->cluster, index);
        return true;
    }
    bool partial = false;
    if (w->network == PIN_DONOR && m->from == 1 &&
        status(w, 1).state == VSR_STATE_RECOVERING &&
        (m->type == VSR_MSG_NEW_STATE || m->type == VSR_MSG_LOG)) {
        const struct vsr_state_chunk *chunk = m->body;
        CHECK(chunk->state.partial == 1);
        CHECK(chunk->state.committed == BOUNDARY);
        CHECK(chunk->state.log_end == BOUNDARY + 1);
        CHECK(chunk->state.last_normal_view == VSR_VIEW_FIRST(0));
        partial = m->type == VSR_MSG_NEW_STATE && chunk->first == 0;
    }
    if (!mem_cluster_deliver(w->cluster, index))
        return false;
    w->partial_seen |= partial;
    return true;
}

/* One action. STORE/SYNC execution and notification are separate cut points:
 * a disk can keep a write the core never heard had finished. At quiescence
 * tick every replica in ID order, one TIME event per step. */
static void step(struct world *w)
{
    for (uint64_t id = 1; id <= NODES; id++) {
        struct mem_node *node = w->nodes[id];
        if (node == NULL)
            continue;
        for (size_t j = 0; j < mem_node_effects(node); j++) {
            const struct vsr_op *op = mem_node_effect(node, j);
            if (op->type == VSR_OP_SYNC && w->hold_full_sync && id != 3)
                continue;
            if (op->type == VSR_OP_STORE || op->type == VSR_OP_SYNC) {
                if (w->executed[id] == 0) {
                    if (!mem_node_execute(node, j, VSR_IO_OK))
                        continue;
                    w->executed[id] = op->id;
                    goto done;
                }
                if (w->executed[id] != op->id)
                    continue;
                if (!mem_node_complete(node, j, VSR_IO_OK))
                    continue;
                w->executed[id] = 0;
                goto done;
            }
            if (mem_node_complete(node, j, VSR_IO_OK))
                goto done;
        }
        const struct mem_step s = mem_node_event(node, NULL);
        if (s.emitted != 0 || (s.flags & VSR_UPDATE_MORE) != 0)
            goto done;
    }
    for (size_t i = 0; i < mem_cluster_messages(w->cluster); i++)
        if (deliver(w, i))
            goto done;
    do {
        if (w->clocked == NODES) {
            w->now++;
            w->clocked = 0;
        }
        w->clocked++;
    } while (w->nodes[w->clocked] == NULL);
    CHECK(mem_node_time(w->nodes[w->clocked], w->now).consumed == 1);
done:
    check(w);
}

static void submit(struct world *w, uint64_t at, uint64_t client, uint32_t type,
                   const void *body)
{
    const struct vsr_request request = {
        {{client, 1}, 1}, status(w, at).epoch, type, 0, body};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, client, &request, 1};
    CHECK(mem_node_event(w->nodes[at], &event).consumed == 1);
    check(w);
}

static void command(struct world *w, uint64_t at, uint64_t client,
                    const char *text)
{
    const struct vsr_span span = {text, strlen(text)};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    submit(w, at, client, VSR_REQUEST_COMMAND, &body);
}

static bool answered(const struct world *w, uint64_t id, uint64_t client,
                     uint64_t op)
{
    for (size_t i = 0; i < mem_node_replies(w->nodes[id]); i++) {
        uint64_t route;
        const struct vsr_reply *reply = mem_node_reply(w->nodes[id], i, &route);
        if (route == client && reply->status == VSR_REPLY_OK) {
            CHECK(reply->op == op);
            return true;
        }
    }
    return false;
}

static void build(struct world *w, const struct vsr_membership *old,
                  const struct vsr_membership *next)
{
    *w = (struct world){.cluster = mem_cluster_create(), .next = next};
    for (uint64_t id = 1; id <= NODES; id++) {
        if (!in_group(old, id) && !in_group(next, id))
            continue;
        struct vsr_options options = mem_options(id, old);
        options.durability = VSR_REPLICATED;
        if (!in_group(old, id)) {
            options.start_mode = VSR_START_JOIN;
            options.join_role = VSR_MEMBER_FULL;
        }
        w->nodes[id] = mem_cluster_add(w->cluster, &options);
    }
    for (unsigned i = 0; status(w, 1).state != VSR_STATE_NORMAL; i++) {
        CHECK(i < MAX_STEPS);
        step(w);
    }
    command(w, 1, 100, "before");
    while (w->now < 30)
        step(w);
    CHECK(answered(w, 1, 100, 1));
    for (uint64_t id = 1; id <= NODES; id++) {
        if (w->nodes[id] == NULL)
            continue;
        CHECK(status(w, id).committed == 1);
        if (status(w, id).role == VSR_MEMBER_FULL)
            CHECK(status(w, id).applied == 1);
        /* Give every node an intact initial disk, including the learners.
         * All later durability in the matrix comes from the core's SYNCs. */
        mem_node_flush(w->nodes[id]);
        mem_node_keep_unflushed(w->nodes[id]);
    }
}

struct retained {
    bool boundary;
    unsigned installed;
};

static struct retained retained(const struct world *w, bool readable)
{
    struct retained r = {0};
    for (uint64_t id = 1; id <= NODES; id++) {
        if (w->nodes[id] == NULL)
            continue;
        const uint64_t seq = frontier(mem_node_store(w->nodes[id]), readable);
        r.boundary |= knows_boundary(w, id, seq);
        r.installed += installed(w, id, seq);
    }
    return r;
}

static void outage(struct world *w, bool mixed, unsigned cut)
{
    unsigned votes = retained(w, false).installed;
    for (uint64_t id = 1; id <= NODES; id++) {
        if (w->nodes[id] == NULL)
            continue;
        struct mem_store *store = mem_node_store(w->nodes[id]);
        const uint64_t durable = mem_store_durable(store);
        uint64_t keep = durable;
        if (mixed) {
            const uint64_t gap = mem_store_readable(store) - durable;
            keep += w->network == PIN_INSTALL ? gap : (cut + id) % (gap + 1);
            if (!installed(w, id, durable) && installed(w, id, keep)) {
                /* A surviving readable INSTALLED record is also a vote fence
                 * on the next boot. Stay in the window that needs no round. */
                if (votes == w->next->faults)
                    while (installed(w, id, keep))
                        --keep;
                else
                    ++votes;
            }
        }
        CHECK(keep != 0);
        mem_node_crash_keep(w->nodes[id], keep);
        CHECK(mem_store_durable(store) == keep);
        w->executed[id] = 0;
    }
    while (mem_cluster_messages(w->cluster) != 0)
        mem_cluster_drop(w->cluster, 0);
    for (uint64_t id = 1; id <= NODES; id++)
        if (w->nodes[id] != NULL)
            CHECK(mem_node_restart(w->nodes[id], (struct vsr_id){id, 2}) ==
                  VSR_OK);
    w->clocked = NODES;
}

/* The current members must agree on one NORMAL group; the removed ones must
 * retire once they can hear the promises. Return the primary, or zero. */
static bool has_history(const struct world *w, uint64_t id, uint64_t op)
{
    const struct vsr_status s = status(w, id);
    return s.role == VSR_MEMBER_FULL ? s.applied >= op : s.committed >= op;
}

static uint64_t converged(const struct world *w)
{
    const struct vsr_status p = status(w, w->next->members[0].id);
    for (uint64_t id = 1; id <= NODES; id++) {
        if (w->nodes[id] == NULL)
            continue;
        const struct vsr_status s = status(w, id);
        if (in_group(w->next, id)) {
            if (s.epoch != 1 || s.configuration->phase != VSR_EPOCH_STEADY ||
                s.state != VSR_STATE_NORMAL || s.view != p.view ||
                s.primary != p.primary || !has_history(w, id, BOUNDARY))
                return 0;
            CHECK(s.restart == 0);
        } else if (w->network == OPEN &&
                   (s.epoch != 1 || s.state != VSR_STATE_RETIRED)) {
            return 0;
        }
    }
    return p.primary;
}

static void check_history(const struct world *w, uint64_t id, uint64_t op,
                          uint64_t client, uint32_t type, const char *text)
{
    const struct vsr_entry *entry = mem_node_history(w->nodes[id], op);
    CHECK(entry != NULL && entry->request.client.hi == client &&
          entry->request.client.lo == 1 && entry->request.number == 1 &&
          entry->type == type);
    if (type == VSR_REQUEST_COMMAND) {
        const struct vsr_span span = {text, strlen(text)};
        const struct vsr_blob body = {&span, span.size, 1, 0};
        CHECK(mem_blob_equal(entry->body, &body));
    } else {
        const struct vsr_membership *group = entry->body;
        CHECK(group->epoch == 1 && group->count == MEMBERS && group->faults == 1);
        for (uint32_t i = 0; i < MEMBERS; i++) {
            CHECK(group->members[i].id == w->next->members[i].id);
            CHECK(group->members[i].role == w->next->members[i].role);
        }
    }
}

static void finish(struct world *w, unsigned cut, bool readable)
{
    uint64_t primary;
    for (unsigned i = 0; (primary = converged(w)) == 0; i++) {
        if (i == MAX_STEPS)
            fprintf(stderr, "epoch 1 did not converge: cut %u, %s prefix\n", cut,
                    readable ? "mixed" : "durable");
        CHECK(i < MAX_STEPS);
        step(w);
    }
    CHECK(in_group(w->next, primary));
    const uint64_t after = status(w, primary).committed + 1;
    command(w, primary, 102, "after");
    for (unsigned i = 0;; i++) {
        bool done = answered(w, primary, 102, after);
        for (uint32_t j = 0; j < MEMBERS; j++)
            done &= has_history(w, w->next->members[j].id, after);
        if (done)
            break;
        CHECK(i < MAX_STEPS);
        step(w);
    }
    for (uint32_t j = 0; j < MEMBERS; j++) {
        const uint64_t id = w->next->members[j].id;
        if (w->next->members[j].role != VSR_MEMBER_FULL)
            continue;
        check_history(w, id, 1, 100, VSR_REQUEST_COMMAND, "before");
        check_history(w, id, BOUNDARY, 101, VSR_REQUEST_RECONFIGURE, NULL);
        check_history(w, id, after, 102, VSR_REQUEST_COMMAND, "after");
    }
}

static void matrix(const struct vsr_membership *next, bool mixed)
{
    unsigned covered[2] = {0};
    unsigned too_early = 0;
    for (unsigned cut = 0;; cut++) {
        CHECK(cut < MAX_STEPS);
        struct world w;
        build(&w, &seed, next);
        submit(&w, 1, 101, VSR_REQUEST_RECONFIGURE, next);
        for (unsigned i = 0; i < cut; i++)
            step(&w);
        const struct retained disk = retained(&w, false);
        /* Beyond here a quorum of disks has installed the new epoch, which
         * needs the group restart round. */
        if (disk.installed > next->faults) {
            mem_cluster_destroy(w.cluster);
            break;
        }
        if (disk.boundary) {
            covered[disk.installed]++;
            outage(&w, mixed, cut);
            finish(&w, cut, mixed);
        } else {
            /* An outage here needs the round in the old epoch instead. */
            too_early++;
        }
        mem_cluster_destroy(w.cluster);
    }
    CHECK(too_early != 0 && covered[0] != 0 && covered[1] != 0);
    printf("cuts: %u before the boundary flush; %u with no installed member; "
           "%u with one; stop at two\n", too_early, covered[0], covered[1]);
}

static void partial(void)
{
    struct world w;
    build(&w, &seed, &overlap);
    w.network = PIN_INSTALL;
    submit(&w, 1, 101, VSR_REQUEST_RECONFIGURE, w.next);
    for (unsigned i = 0; status(&w, 1).state != VSR_STATE_NORMAL ||
                         status(&w, 1).epoch != 1;
         i++) {
        CHECK(i < MAX_STEPS);
        step(&w);
    }
    CHECK(retained(&w, false).installed == 1);
    for (uint64_t id = 2; id <= MEMBERS; id++) {
        const struct mem_store *peer = mem_node_store(w.nodes[id]);
        for (unsigned i = 0;; i++) {
            const struct vsr_recovered *record =
                mem_store_recovered(peer, mem_store_readable(peer));
            if (record->hard.epoch->current->epoch == 1) {
                CHECK(record->hard.epoch->phase == VSR_EPOCH_TRANSFERRING);
                CHECK(record->hard.committed < BOUNDARY);
                break;
            }
            CHECK(i < MAX_STEPS);
            step(&w);
        }
    }
    command(&w, 1, 103, "uncommitted tail");
    const struct mem_store *store = mem_node_store(w.nodes[1]);
    for (unsigned i = 0; mem_store_entry(store, mem_store_readable(store),
                                        BOUNDARY + 1) == NULL;
         i++) {
        CHECK(i < MAX_STEPS);
        step(&w);
    }
    CHECK(status(&w, 1).committed == BOUNDARY);
    CHECK(!answered(&w, 1, 103, BOUNDARY + 1));
    outage(&w, true, 0);
    CHECK(mem_store_entry(store, mem_store_durable(store), BOUNDARY + 1) != NULL);
    w.network = PIN_DONOR;
    finish(&w, 0, true);
    CHECK(w.partial_seen);
    mem_cluster_destroy(w.cluster);
}

/* The old primary told its witness that the boundary committed, but only
 * the witness completed its flush before the outage. */
static void witness_first(void)
{
    const struct vsr_membership old = {0, shared, MEMBERS, 1};
    struct world w;
    build(&w, &old, &disjoint);
    w.hold_full_sync = true;
    submit(&w, 1, 101, VSR_REQUEST_RECONFIGURE, w.next);
    const struct mem_store *store = mem_node_store(w.nodes[3]);
    for (unsigned i = 0; !knows_boundary(&w, 3, mem_store_durable(store)); i++) {
        CHECK(i < MAX_STEPS);
        step(&w);
    }
    CHECK(retained(&w, false).installed == 0);
    for (uint64_t id = 1; id <= NODES; ++id)
        if (id != 3)
            CHECK(!knows_boundary(&w, id,
                                  mem_store_durable(mem_node_store(w.nodes[id]))));
    outage(&w, false, 0);
    w.hold_full_sync = false;
    finish(&w, 0, false);
    mem_cluster_destroy(w.cluster);
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : "";
    if (strncmp("overlap durable", only, strlen(only)) == 0) {
        puts("overlap durable");
        matrix(&overlap, false);
    }
    if (strncmp("overlap mixed", only, strlen(only)) == 0) {
        puts("overlap mixed");
        matrix(&overlap, true);
    }
    if (strncmp("disjoint durable", only, strlen(only)) == 0) {
        puts("disjoint durable");
        matrix(&disjoint, false);
    }
    if (strncmp("disjoint mixed", only, strlen(only)) == 0) {
        puts("disjoint mixed");
        matrix(&disjoint, true);
    }
    if (strncmp("partial", only, strlen(only)) == 0) {
        puts("partial");
        partial();
    }
    if (strncmp("witness first", only, strlen(only)) == 0) {
        puts("witness first");
        witness_first();
    }
    return 0;
}
