#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdio.h>

/* Task 921: a late member must compare before dropping data (and task 905:
 * its public progress belongs to its old history until NORMAL is safe).
 * Real CAPTUREs produce both images; synthetic hard states stand in for the
 * outcome of a restart round. Crash and reboot at each STORE of one join,
 * retaining exactly the media prefix possible at the chosen cut. */

enum { JOINER = 1, DONOR = 3, OLD_END = 9, NEW_END = 7, MAX_STORES = 32 };
enum base { OWN, REMOTE, EMPTY };
enum cut { BEFORE_STORE, BEFORE_SYNC, AFTER_SYNC };

static const struct vsr_member members[] = {{JOINER, VSR_MEMBER_FULL, 0},
                                            {2, VSR_MEMBER_FULL, 0},
                                            {DONOR, VSR_MEMBER_FULL, 0}};
static const struct vsr_membership group = {0, members, 3, 1};
static const struct vsr_epoch epoch = {&group, NULL, 0, VSR_EPOCH_STEADY, 0};
static const uint64_t old_view = VSR_VIEW_FIRST(1);
static const uint64_t new_view = VSR_VIEW_FIRST(2);
static const struct vsr_span bodies[] = {{"old", 3}, {"new", 3}};
static const struct vsr_blob old_body = {&bodies[0], 3, 1, 0};
static const struct vsr_blob new_body = {&bodies[1], 3, 1, 0};
static const struct vsr_id lost_client = {OLD_END, 1};

struct scenario {
    uint64_t own, donor, common;
    enum base base;
};

struct write {
    uint64_t sequence;
    uint32_t changes;
};

struct fixture {
    const struct scenario *scenario;
    struct mem_cluster *cluster;
    struct mem_node *joiner, *donor;
    uint64_t now;
    struct vsr_id own_image, donor_image;
    struct write writes[MAX_STORES];
    size_t count;
    uint64_t issued, restore, normal, stop_sequence, reboot_sequence;
    struct vsr_status previous;
    uint32_t fetched, installed;
    bool compared_own;
    bool refuse_probe, refused;
    bool connected, watching;
};

static struct vsr_status status(struct mem_node *node)
{
    struct vsr_status s;
    vsr_get_status(mem_node_core(node), &s);
    if (s.failure.code != VSR_FAILURE_NONE)
        fprintf(stderr,
                "replica %" PRIu64 " failed: code=%" PRIu32 " state=%" PRIu32
                " view=%" PRIu64 "\n",
                mem_node_id(node), s.failure.code, s.state, s.view);
    CHECK(s.failure.code == VSR_FAILURE_NONE);
    return s;
}

static struct vsr_entry entry(const struct scenario *c, bool later, uint64_t op)
{
    const bool changed = later && op > c->common;
    return (struct vsr_entry){op,
                              0,
                              op == 1   ? 0
                              : changed ? new_view
                                        : old_view,
                              {{op + (changed ? OLD_END : 0), 1}, 1},
                              VSR_REQUEST_COMMAND,
                              0,
                              changed ? &new_body : &old_body};
}

static struct vsr_hard_state hard(const struct scenario *c, bool later,
                                  uint64_t committed)
{
    const uint64_t view = later ? new_view : old_view;
    return (struct vsr_hard_state){.view = view,
                                   .last_normal_view = view,
                                   .committed = committed,
                                   .promised = view,
                                   .survived = later ? c->common : 1,
                                   .epoch = &epoch,
                                   .state = VSR_HARD_NORMAL,
                                   .role = VSR_MEMBER_FULL,
                                   .origin = later ? 1u : 0u};
}

static const struct vsr_recovered *saved(struct mem_node *node, uint64_t seq)
{
    const struct vsr_recovered *r =
        mem_store_recovered(mem_node_store(node), seq);
    CHECK(r != NULL);
    return r;
}

static uint64_t base_op(const struct scenario *c)
{
    return c->base == OWN ? c->own : c->base == REMOTE ? c->donor : 0;
}

static bool same_id(struct vsr_id a, struct vsr_id b)
{
    return a.hi == b.hi && a.lo == b.lo;
}

static bool base_image(const struct fixture *f, const struct vsr_checkpoint *cp)
{
    const struct scenario *c = f->scenario;
    return c->base == EMPTY
               ? cp == NULL
               : cp != NULL && cp->op == base_op(c) &&
                     same_id(cp->id,
                             c->base == OWN ? f->own_image : f->donor_image);
}

static void check_restore(struct fixture *f)
{
    const struct scenario *c = f->scenario;
    const uint64_t base = base_op(c);
    const struct mem_store *store = mem_node_store(f->joiner);
    const struct vsr_recovered *r = saved(f->joiner, f->restore);
    const bool retained = base >= c->own;
    CHECK(base_image(f, r->checkpoint));
    CHECK(r->hard.committed == base && r->clients_through == base);
    CHECK(r->hard.view == new_view && r->hard.last_normal_view == old_view);
    CHECK(r->log_begin == base + 1);
    CHECK(r->log_end == (retained ? OLD_END + 1 : base + 1));
    CHECK(r->hard.partial == (retained ? 1u : 0u));
    for (uint64_t op = 1; op <= base; op++) {
        const struct vsr_entry e = entry(c, c->base == REMOTE, op);
        const struct vsr_client_record *client =
            mem_store_client(store, f->restore, e.request.client);
        CHECK(client != NULL && client->op == op);
    }
    const uint64_t old_clients =
        c->base == REMOTE && c->common < base ? c->common : base;
    for (uint64_t op = old_clients + 1; op <= OLD_END; op++) {
        const struct vsr_entry old = entry(c, false, op);
        CHECK(mem_store_client(store, f->restore, old.request.client) == NULL);
    }
    for (uint64_t op = r->log_begin; op < r->log_end; op++) {
        const struct vsr_entry old = entry(c, false, op);
        const struct vsr_entry *local = mem_store_entry(store, f->restore, op);
        CHECK(local != NULL && mem_entry_equal(local, &old));
    }
}

static void observe_store(struct fixture *f, const struct vsr_store *store)
{
    const struct scenario *c = f->scenario;
    const struct vsr_hard_state *h = NULL;
    uint32_t changes = 0;
    for (uint32_t i = 0; i < store->count; i++) {
        const struct vsr_change *change = &store->changes[i];
        changes |= UINT32_C(1) << change->type;
        if (change->type == VSR_STORE_HARD_STATE) {
            h = change->data;
        } else if (change->type == VSR_STORE_RESTORE_CHECKPOINT) {
            CHECK(f->restore == 0 && store->count == 2);
            CHECK(base_image(f, change->data));
            if (c->donor < c->own && c->own <= NEW_END)
                CHECK(f->compared_own);
            f->restore = store->sequence;
        } else {
            CHECK(f->restore != 0 && f->installed == 1);
            if (c->base == OWN && (change->type == VSR_STORE_TRUNCATE ||
                                   change->type == VSR_STORE_APPEND))
                CHECK(change->first > c->common);
        }
    }
    CHECK(f->normal == 0);
    if (h != NULL && h->state == VSR_HARD_NORMAL) {
        CHECK(f->installed == 1 && h->view == new_view);
        CHECK(h->last_normal_view == new_view && h->committed == NEW_END);
        CHECK(h->survived == c->common && h->origin == 1 && h->partial == 0);
        f->normal = store->sequence;
    } else if (h != NULL) {
        CHECK(h->last_normal_view == old_view);
        if (store->sequence == f->restore)
            CHECK(h->committed == base_op(c));
        if (f->restore == 0)
            CHECK(h->committed == OLD_END);
    }
    CHECK(f->count < MAX_STORES && store->sequence == f->issued + 1);
    f->writes[f->count++] = (struct write){store->sequence, changes};
    f->issued = store->sequence;
}

/* The old public frontiers may start lower in a new incarnation. Once LOAD
 * has brought them back, they cannot retreat without installing a new number. */
static void observe_reboot(struct fixture *f, const struct vsr_status *s)
{
    if (f->reboot_sequence == 0 || s->durable_sequence < f->reboot_sequence)
        return;
    CHECK(s->restart >= f->previous.restart);
    if (s->restart == 1) {
        if (f->previous.restart == 1) {
            CHECK(s->committed >= f->previous.committed);
            CHECK(s->applied >= f->previous.applied);
            CHECK(s->survived == f->previous.survived);
        }
        CHECK(s->state != VSR_STATE_NORMAL || s->view == old_view);
    } else {
        CHECK(s->restart == 2 && s->survived == f->scenario->common);
        const struct vsr_recovered *r = saved(f->joiner, s->durable_sequence);
        CHECK(r->hard.state == VSR_HARD_NORMAL &&
              r->hard.last_normal_view == new_view);
    }
    f->previous = *s;
}

/* Called at every step, not just at quiescence. STORE completion makes a
 * revision readable; only SYNC completion makes it safe for this core. */
static void observe(struct fixture *f)
{
    const struct vsr_status s = status(f->joiner);
    if (!f->watching) {
        observe_reboot(f, &s);
        return;
    }
    for (size_t i = 0; i < mem_node_effects(f->joiner); i++) {
        const struct vsr_op *op = mem_node_effect(f->joiner, i);
        if (op->type == VSR_OP_STORE) {
            const struct vsr_store *store = op->data;
            if (store->sequence > f->issued)
                observe_store(f, store);
        }
    }
    if (f->normal == 0 || s.durable_sequence < f->normal) {
        CHECK(s.restart == 1 && s.survived == 1);
        CHECK(s.committed == OLD_END && s.applied == OLD_END);
        CHECK(s.state != VSR_STATE_NORMAL || s.view == old_view);
    } else {
        CHECK(s.restart == 2 && s.survived == f->scenario->common);
        CHECK(s.committed == NEW_END && s.applied == NEW_END);
        CHECK(s.state == VSR_STATE_NORMAL);
    }
}

static bool complete(struct fixture *f, struct mem_node *node, size_t index)
{
    const struct vsr_op *op = mem_node_effect(node, index);
    const uint32_t type = op->type;
    const uint64_t sequence =
        type == VSR_OP_STORE ? ((const struct vsr_store *)op->data)->sequence
                             : 0;
    const bool watch = f->watching && node == f->joiner;
    if (watch && f->stop_sequence != 0 && sequence > f->stop_sequence)
        return false;
    if (watch && type == VSR_OP_SNAPSHOT_FETCH) {
        const struct vsr_snapshot_task *task = op->data;
        CHECK(f->scenario->base == REMOTE && task->peer == DONOR);
        CHECK(base_image(f, task->checkpoint));
    }
    if (watch && type == VSR_OP_SNAPSHOT_INSTALL) {
        const struct vsr_snapshot_task *task = op->data;
        CHECK(f->restore != 0 && status(node).durable_sequence >= f->restore);
        CHECK(task->op == base_op(f->scenario) &&
              base_image(f, task->checkpoint));
    }
    if (!mem_node_complete(node, index, VSR_IO_OK))
        return false;
    if (watch) {
        f->fetched += type == VSR_OP_SNAPSHOT_FETCH ? 1u : 0u;
        f->installed += type == VSR_OP_SNAPSHOT_INSTALL ? 1u : 0u;
        if (sequence != 0 && sequence == f->restore)
            check_restore(f);
    }
    return true;
}

static bool deliver(struct fixture *f, size_t i)
{
    uint64_t to;
    const struct vsr_message *m = mem_cluster_message(f->cluster, i, &to);
    bool compared = false;
    if (!f->connected || to == 2) {
        mem_cluster_drop(f->cluster, i);
        return true;
    }
    if (f->watching && m->from == JOINER &&
        (m->type == VSR_MSG_GET_LOG || m->type == VSR_MSG_GET_STATE)) {
        const struct vsr_fetch *r = m->body;
        if (r->first != 0 && f->scenario->base == OWN &&
            r->first <= f->scenario->common)
            CHECK(r->end == r->first + 1 && r->max_entries == 1);
    }
    if (f->watching && m->from == DONOR &&
        (m->type == VSR_MSG_LOG || m->type == VSR_MSG_NEW_STATE) &&
        f->scenario->donor < f->scenario->own && f->restore == 0) {
        const struct vsr_state_chunk *chunk = m->body;
        if (chunk->first == f->scenario->own) {
            if (f->refuse_probe && !f->refused) {
                /* The retained range can expire before its closing entry is
                 * fetched. Refuse once; the next selection can prove it. */
                struct vsr_state_chunk refusal = *chunk;
                refusal.state.entries = (struct vsr_entries){0};
                refusal.next = refusal.first;
                struct vsr_message unavailable = *m;
                unavailable.type = VSR_MSG_STATE_UNAVAILABLE;
                unavailable.body = &refusal;
                const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0,
                                                &unavailable, 1};
                CHECK(mem_node_event(f->joiner, &event).consumed == 1);
                mem_cluster_drop(f->cluster, i);
                f->refused = true;
                return true;
            }
            const struct vsr_entries *entries = &chunk->state.entries;
            const struct vsr_entry own =
                entry(f->scenario, false, chunk->first);
            const struct vsr_entry donor =
                entry(f->scenario, true, chunk->first);
            CHECK(entries->count == 1 &&
                  mem_entry_equal(entries->entries, &donor));
            CHECK(mem_entry_equal(entries->entries, &own) ==
                  (f->scenario->base == OWN));
            compared = true;
        }
    }
    if (!mem_cluster_deliver(f->cluster, i))
        return false;
    f->compared_own |= compared;
    return true;
}

/* One action at a time so that an emitted STORE or a completed SYNC cannot
 * be crossed between observations. */
static bool turn(struct fixture *f)
{
    struct mem_node *nodes[] = {f->joiner, f->donor};
    for (size_t i = 0; i < 2; i++) {
        struct mem_node *node = nodes[i];
        if (node == NULL)
            continue;
        const struct mem_step step = mem_node_event(node, NULL);
        observe(f);
        if (step.emitted != 0 || (step.flags & VSR_UPDATE_MORE) != 0)
            return true;
        for (size_t j = 0; j < mem_node_effects(node); j++)
            if (complete(f, node, j))
                return true;
    }
    for (size_t i = 0; i < mem_cluster_messages(f->cluster); i++)
        if (deliver(f, i))
            return true;
    return false;
}

static bool step(struct fixture *f)
{
    const bool progress = turn(f);
    observe(f);
    mem_cluster_check(f->cluster);
    return progress;
}

static void settle(struct fixture *f)
{
    for (uint32_t i = 0; i < 10000; i++)
        if (!step(f))
            return;
    CHECK(false);
}

static void time_node(struct fixture *f, struct mem_node *node)
{
    CHECK(mem_node_time(node, f->now).consumed == 1);
    observe(f);
    mem_cluster_check(f->cluster);
}

static void append_seed(struct fixture *f, struct mem_node *node, bool later,
                        uint64_t first, uint64_t end)
{
    enum { BATCH = 8 };
    while (first <= end) {
        const uint64_t last = end - first < BATCH ? end : first + BATCH - 1;
        struct vsr_entry entries[BATCH];
        for (uint64_t op = first; op <= last; op++)
            entries[op - first] = entry(f->scenario, later, op);
        struct vsr_hard_state h = hard(f->scenario, later, last);
        const struct vsr_change changes[] = {
            {VSR_STORE_APPEND, (uint32_t)(last - first + 1), first, entries},
            {VSR_STORE_HARD_STATE, 1, 0, &h}};
        const uint64_t seq = mem_store_readable(mem_node_store(node)) + 1;
        mem_node_seed_store(node, &(struct vsr_store){seq, changes, 2, 0});
        first = last + 1;
    }
}

static void seed(struct fixture *f, bool later)
{
    const uint64_t id = later ? DONOR : JOINER;
    const uint64_t cp = later ? f->scenario->donor : f->scenario->own;
    const uint64_t end = later ? NEW_END : OLD_END;
    struct vsr_options options = mem_options(id, &group);
    struct mem_node *node = mem_cluster_add(f->cluster, &options);
    if (later)
        f->donor = node;
    else
        f->joiner = node;
    mem_node_crash(node);
    const struct vsr_store_identity identity = {options.cluster, id,
                                                VSR_DURABLE, 0};
    const struct vsr_hard_state first = {
        .epoch = &epoch, .state = VSR_HARD_NORMAL, .role = VSR_MEMBER_FULL};
    const struct vsr_change initial[] = {{VSR_STORE_IDENTITY, 1, 0, &identity},
                                         {VSR_STORE_HARD_STATE, 1, 0, &first}};
    mem_node_seed_store(node, &(struct vsr_store){1, initial, 2, 0});

    /* Capture in a view that can describe the history at the checkpoint.
     * Delay the new report until that much of its prefix exists on disk. */
    const uint64_t prefix = cp == 0 ? end : cp;
    append_seed(f, node, later && prefix >= f->scenario->common, 1, prefix);
    CHECK(mem_node_restart(node, (struct vsr_id){id, 2}) == VSR_OK);
    time_node(f, node);
    settle(f);
    CHECK(status(node).state == VSR_STATE_NORMAL &&
          status(node).applied == prefix);
    if (cp != 0) {
        const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
        CHECK(mem_node_event(node, &hint).consumed == 1);
        settle(f);
        const uint64_t seq = mem_store_durable(mem_node_store(node));
        const struct vsr_recovered *r = saved(node, seq);
        CHECK(r->checkpoint != NULL && r->checkpoint->op == cp);
        CHECK(r->log_begin == cp + 1);
        if (later)
            f->donor_image = r->checkpoint->id;
        else
            f->own_image = r->checkpoint->id;
        mem_node_crash(node);
        append_seed(f, node, later, cp + 1, end);
        CHECK(mem_node_restart(node, (struct vsr_id){id, 3}) == VSR_OK);
        time_node(f, node);
        settle(f);
    }
    const struct vsr_status s = status(node);
    CHECK(s.state == VSR_STATE_NORMAL && s.applied == end &&
          s.committed == end);
    CHECK(s.view == (later ? new_view : old_view));
}

static struct fixture start(const struct scenario *c)
{
    struct fixture f = {.scenario = c, .cluster = mem_cluster_create()};
    seed(&f, false);
    seed(&f, true);
    struct mem_store *store = mem_node_store(f.joiner);
    f.issued = mem_store_durable(store);
    CHECK(f.issued == mem_store_readable(store));
    CHECK(mem_store_client(store, f.issued, lost_client) != NULL);
    f.connected = f.watching = true;
    observe(&f);
    return f;
}

static void tick(struct fixture *f)
{
    f->now += 5;
    time_node(f, f->donor);
    time_node(f, f->joiner);
}

static bool joined(struct fixture *f)
{
    const struct vsr_status s = status(f->joiner);
    return s.state == VSR_STATE_NORMAL && s.restart == 2;
}

static void converge(struct fixture *f)
{
    for (uint32_t i = 0; i < 100 && !joined(f); i++) {
        tick(f);
        settle(f);
    }
    CHECK(joined(f));
}

static void check_joined(struct fixture *f)
{
    const struct scenario *c = f->scenario;
    const struct vsr_status s = status(f->joiner);
    CHECK(joined(f) && s.view == new_view && s.primary == DONOR);
    CHECK(s.survived == c->common && s.committed == NEW_END &&
          s.applied == NEW_END);
    CHECK(s.checkpoint_op == base_op(c) &&
          mem_node_applied(f->joiner) == NEW_END);
    CHECK(mem_node_checksum(f->joiner) == mem_node_checksum(f->donor));
    const struct mem_store *store = mem_node_store(f->joiner);
    const uint64_t seq = mem_store_durable(store);
    const struct vsr_recovered *r = saved(f->joiner, seq);
    CHECK(base_image(f, r->checkpoint) && r->log_begin == base_op(c) + 1);
    CHECK(r->log_end == NEW_END + 1 && r->hard.committed == NEW_END);
    CHECK(r->hard.state == VSR_HARD_NORMAL &&
          r->hard.last_normal_view == new_view);
    CHECK(r->hard.survived == c->common && r->hard.origin == 1 &&
          r->hard.partial == 0);
    CHECK(r->clients_through == NEW_END);
    for (uint64_t op = c->common + 1; op <= OLD_END; op++) {
        const struct vsr_entry old = entry(c, false, op);
        CHECK(mem_store_client(store, seq, old.request.client) == NULL);
    }
    for (uint64_t op = 1; op <= NEW_END; op++) {
        const struct vsr_entry expected = entry(c, true, op);
        const struct vsr_entry *applied = mem_node_history(f->joiner, op);
        CHECK(applied != NULL && mem_entry_equal(applied, &expected));
        if (op >= r->log_begin) {
            const struct vsr_entry *stored = mem_store_entry(store, seq, op);
            CHECK(stored != NULL && mem_entry_equal(stored, &expected));
        }
        const struct vsr_client_record *client =
            mem_store_client(store, seq, expected.request.client);
        CHECK(client != NULL && client->op == op);
    }
    CHECK(mem_node_history(f->joiner, NEW_END + 1) == NULL);
}

static void crash_at(struct fixture *f, struct write write, enum cut cut)
{
    const struct mem_store *store = mem_node_store(f->joiner);
    const uint64_t seq = write.sequence;
    f->stop_sequence = seq;
    for (uint32_t i = 0; i < 10000; i++) {
        const bool reached = cut == BEFORE_STORE ? f->issued >= seq
                             : cut == BEFORE_SYNC
                                 ? mem_store_readable(store) >= seq
                                 : status(f->joiner).durable_sequence >= seq;
        if (reached)
            break;
        CHECK(!joined(f));
        if (!step(f))
            tick(f);
    }
    CHECK(f->issued >= seq);
    CHECK(f->writes[seq - f->writes[0].sequence].changes == write.changes);
    const uint64_t readable = mem_store_readable(store);
    const uint64_t durable = mem_store_durable(store);
    CHECK(cut == BEFORE_STORE ? readable < seq : readable == seq);
    CHECK(cut == AFTER_SYNC ? durable == seq : durable < seq);
    /* Before execution, a power loss can discard earlier unflushed writes.
     * Before SYNC, let the new readable transaction reach media on its own. */
    const uint64_t keep = cut == BEFORE_STORE ? durable : seq;
    const struct vsr_recovered *r = saved(f->joiner, keep);
    const bool final = f->normal != 0 && keep == f->normal;
    CHECK(r->hard.last_normal_view == (final ? new_view : old_view));
    if (keep == f->restore)
        check_restore(f);
    mem_node_crash_keep(f->joiner, keep);
    CHECK(mem_node_restart(f->joiner, (struct vsr_id){JOINER, 4}) == VSR_OK);
    f->watching = false;
    f->reboot_sequence = keep;
    time_node(f, f->joiner);
}

int main(void)
{
    static const struct scenario cases[] = {
        {3, 2, 5, OWN},    /* Donor log vouches for our newer image. */
        {2, 4, 5, OWN},    /* Our log holds the donor's closing entry. */
        {3, 3, 5, OWN},    /* Both checkpoints close with the same entry. */
        {6, 2, 4, REMOTE}, /* Donor log disproves our newer image. */
        {2, 6, 4, REMOTE}, /* Donor closes with a different entry. */
        {8, 0, 4, EMPTY},  /* Our checkpoint is beyond the entire donor log. */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct fixture f = start(&cases[i]);
        converge(&f);
        check_joined(&f);
        CHECK(f.restore != 0 && f.normal > f.restore && f.installed == 1);
        CHECK(f.fetched == (cases[i].base == REMOTE ? 1u : 0u));
        if (i == 0) {
            for (size_t j = 0; j < f.count; j++) {
                for (enum cut cut = BEFORE_STORE; cut <= AFTER_SYNC; cut++) {
                    struct fixture replay = start(&cases[i]);
                    crash_at(&replay, f.writes[j], cut);
                    converge(&replay);
                    check_joined(&replay);
                    mem_cluster_destroy(replay.cluster);
                }
            }
        }
        mem_cluster_destroy(f.cluster);
    }
    struct fixture refused = start(&cases[0]);
    refused.refuse_probe = true;
    converge(&refused);
    check_joined(&refused);
    CHECK(refused.refused && refused.compared_own && refused.fetched == 0);
    mem_cluster_destroy(refused.cluster);
    return 0;
}
