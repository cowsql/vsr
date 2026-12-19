#include "config.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <stdint.h>
#include <string.h>

/* A hard state is a whole record, and the last one stored wins. Memory takes
 * NORMAL, the end of an owed recovery, a phase and the role that STEADY settles
 * only once their record is safe, so a record built in between must say what
 * that one said (docs/design/decisions/hard-state-continues-the-last.md).
 *
 * Found by `tests/fuzzy/cluster N 1 600 quiet 160` with the seeds 249, 851 and
 * 1517, which failed H6, H7 and H8. The last two have since stopped reaching
 * their schedules.
 *
 * Three members go from epoch 0 to epoch 1. One of them, the subject, has a
 * record issued and not yet taken into memory when something else happens:
 *
 * - normal_then_steady: the NORMAL record of a view that it leads is stored, and
 *   the epochs module, whose promises have come meanwhile, stores STEADY.
 * - normal_then_view: a later view begins while the NORMAL record waits.
 * - steady_then_commitment: STEADY makes it a witness, and a commitment comes.
 * - steady_then_epoch: the same STEADY waits, and it learns epoch 2.
 * - installed_then_epoch: its INSTALLED record waits, and it learns epoch 2.
 * - recovered_then_epoch: the NORMAL record that ends an owed recovery waits, and
 *   it learns the next epoch.
 * - installed_then_offer: the INSTALLED record of a later view is safe, and a
 *   GET_STATE comes before the next poll.
 * - steady_and_restore: a transfer restores a checkpoint for a member that STEADY
 *   makes a witness, with the last promise at every step of it. Its RESTORE
 *   carries the role too.
 *
 * Every record that the subject issues is compared with the one before it. */

enum { NODES = 3, FIRST = 0, SECOND = 1, THIRD = 2 };
#define ANY_STATE UINT32_MAX

struct record {
    uint64_t sequence;
    uint64_t view;
    uint64_t last_normal_view;
    uint64_t committed;
    uint64_t epoch;
    uint32_t phase;
    uint32_t state;
    uint32_t role;
    uint32_t recovery_owed;
};

enum traffic {
    OPEN,        /* Everything is delivered. */
    PROMISELESS, /* EPOCH_STARTED to the subject stays queued. */
    LOGLESS,     /* PREPARE and COMMIT to the subject are lost. */
    CUT          /* Everything to and from member `cut` is lost. */
};

struct schedule {
    struct mem_cluster *cluster;
    struct mem_node *nodes[NODES];
    uint64_t now;
    uint32_t subject;
    uint32_t cut;
    enum traffic traffic;
    struct record last; /* The subject's newest record. */
    /* Its STOREs from this sequence on stay outstanding, 0 for none. */
    uint64_t held;
    /* The first record to hold: in this epoch, state and phase. */
    bool holds;
    uint64_t hold_epoch;
    uint32_t hold_state;
    uint32_t hold_phase;
    uint64_t requests;
};

static struct vsr_status status(const struct schedule *s, uint32_t node)
{
    struct vsr_status result;
    vsr_get_status(mem_node_core(s->nodes[node]), &result);
    CHECK(result.failure.code == VSR_FAILURE_NONE);
    return result;
}

static unsigned rank(uint32_t phase)
{
    return phase == VSR_EPOCH_STEADY ? 2 : phase == VSR_EPOCH_INSTALLED ? 1 : 0;
}

/* What every record must keep of the one before it. */
static void follow(struct schedule *s, uint64_t sequence,
                   const struct vsr_hard_state *hard)
{
    const struct record next = {sequence,
                                hard->view,
                                hard->last_normal_view,
                                hard->committed,
                                hard->epoch->current->epoch,
                                hard->epoch->phase,
                                hard->state,
                                hard->role,
                                hard->recovery_owed};
    if (s->last.sequence != 0 && s->last.epoch == next.epoch) {
        CHECK(rank(next.phase) >= rank(s->last.phase));
        if (s->last.phase == VSR_EPOCH_STEADY)
            CHECK(next.role == s->last.role);
        CHECK(next.committed >= s->last.committed);
    }
    s->last = next;
    if (s->holds && s->held == 0 && next.epoch == s->hold_epoch &&
        (s->hold_state == ANY_STATE || next.state == s->hold_state) &&
        next.phase == s->hold_phase)
        s->held = sequence;
}

static void watch(struct schedule *s)
{
    const struct mem_node *node = s->nodes[s->subject];
    for (size_t i = 0; i < mem_node_effects(node); i++) {
        const struct vsr_op *op = mem_node_effect(node, i);
        if (op->type != VSR_OP_STORE)
            continue;
        const struct vsr_store *store = op->data;
        for (uint32_t j = 0; j < store->count; j++)
            if (store->changes[j].type == VSR_STORE_HARD_STATE &&
                store->sequence > s->last.sequence)
                follow(s, store->sequence, store->changes[j].data);
    }
}

static bool held(const struct schedule *s, uint32_t node,
                 const struct vsr_op *op)
{
    return s->held != 0 && node == s->subject && op->type == VSR_OP_STORE &&
           ((const struct vsr_store *)op->data)->sequence >= s->held;
}

static void hold(struct schedule *s, uint64_t epoch, uint32_t state,
                 uint32_t phase)
{
    s->holds = true;
    s->held = 0;
    s->hold_epoch = epoch;
    s->hold_state = state;
    s->hold_phase = phase;
}

static void release(struct schedule *s)
{
    s->holds = false;
    s->held = 0;
}

static bool lost(const struct schedule *s, const struct vsr_message *message,
                 uint64_t to)
{
    if (s->traffic == CUT)
        return message->from == s->cut + 1 || to == s->cut + 1;
    return s->traffic == LOGLESS && to == s->subject + 1 &&
           (message->type == VSR_MSG_PREPARE ||
            message->type == VSR_MSG_COMMIT);
}

static bool step(struct schedule *s, uint32_t node)
{
    const struct mem_step result = mem_node_event(s->nodes[node], NULL);
    CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
    watch(s);
    return result.emitted != 0 || (result.flags & VSR_UPDATE_MORE) != 0;
}

static bool complete(struct schedule *s, uint32_t node)
{
    for (size_t i = 0; i < mem_node_effects(s->nodes[node]); i++) {
        if (held(s, node, mem_node_effect(s->nodes[node], i)))
            continue;
        if (mem_node_complete(s->nodes[node], i, VSR_IO_OK)) {
            watch(s);
            return true;
        }
    }
    return false;
}

static bool deliver(struct schedule *s)
{
    for (size_t i = 0; i < mem_cluster_messages(s->cluster); i++) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(s->cluster, i, &to);
        if (lost(s, message, to)) {
            mem_cluster_drop(s->cluster, i);
            return true;
        }
        if (s->traffic == PROMISELESS && to == s->subject + 1 &&
            message->type == VSR_MSG_EPOCH_STARTED)
            continue;
        if (mem_cluster_deliver(s->cluster, i)) {
            watch(s);
            return true;
        }
    }
    return false;
}

static void drive(struct schedule *s)
{
    for (size_t turn = 0; turn < 100000; turn++) {
        bool progress = false;
        for (uint32_t i = 0; i < NODES; i++) {
            progress |= step(s, i);
            progress |= complete(s, i);
        }
        progress |= deliver(s);
        mem_cluster_check(s->cluster);
        if (!progress)
            return;
    }
    CHECK(false);
}

static void tick(struct schedule *s, uint32_t node)
{
    /* Pending output may consume the work quantum before TIME admission. */
    for (unsigned attempt = 0; attempt < 10000; attempt++) {
        const struct mem_step result = mem_node_time(s->nodes[node], s->now);
        CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
        watch(s);
        if (result.consumed == 1)
            return;
    }
    CHECK(false);
}

static void advance(struct schedule *s, uint64_t by)
{
    s->now += by;
    for (uint32_t i = 0; i < NODES; i++)
        tick(s, i);
    drive(s);
}

static bool settled(const struct schedule *s, uint64_t epoch)
{
    const struct vsr_status first = status(s, FIRST);
    for (uint32_t i = 0; i < NODES; i++) {
        const struct vsr_status current = status(s, i);
        if (current.state != VSR_STATE_NORMAL || current.epoch != epoch ||
            current.configuration->phase != VSR_EPOCH_STEADY ||
            current.view != first.view || current.committed != first.committed)
            return false;
    }
    return true;
}

/* Every member NORMAL and STEADY in the epoch, in one view, with the same
 * commitment and with the role that the epoch gives it. */
static void settle(struct schedule *s, uint64_t epoch)
{
    drive(s);
    for (unsigned round = 0; !settled(s, epoch); round++) {
        CHECK(round < 256);
        advance(s, 10);
    }
    for (uint32_t i = 0; i < NODES; i++) {
        const struct vsr_status current = status(s, i);
        CHECK(current.role == current.configuration->current->members[i].role);
        CHECK(i != s->subject || current.role == s->last.role);
    }
}

static uint32_t leader(const struct schedule *s, uint64_t epoch)
{
    for (uint32_t i = 0; i < NODES; i++) {
        const struct vsr_status current = status(s, i);
        if (current.state == VSR_STATE_NORMAL && current.epoch == epoch &&
            current.primary == i + 1u)
            return i;
    }
    CHECK(false);
    return 0;
}

static void submit(struct schedule *s, const struct vsr_request *request)
{
    struct mem_node *node = s->nodes[leader(s, request->epoch)];
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, 1, request, 1};
    const struct mem_step result = mem_node_event(node, &event);
    CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
    CHECK(result.consumed == 1);
}

static void command(struct schedule *s, uint64_t epoch)
{
    const struct vsr_span span = {"continues", 9};
    const struct vsr_blob body = {&span, 9, 1, 0};
    const struct vsr_request request = {
        {{8, 1}, ++s->requests}, epoch, VSR_REQUEST_COMMAND, 0, &body};
    submit(s, &request);
    drive(s);
}

static void fill(struct vsr_member *members, uint32_t third)
{
    members[FIRST] = (struct vsr_member){1, VSR_MEMBER_FULL, 0};
    members[SECOND] = (struct vsr_member){2, VSR_MEMBER_FULL, 0};
    members[THIRD] = (struct vsr_member){3, third, 0};
}

/* Proposes an epoch in which member 3 has the given role. */
static void reconfigure(struct schedule *s, uint64_t epoch, uint32_t third)
{
    struct vsr_member members[NODES];
    fill(members, third);
    const struct vsr_membership next = {epoch, members, NODES, 1};
    const struct vsr_request request = {
        {{7, epoch}, 1}, epoch - 1, VSR_REQUEST_RECONFIGURE, 0, &next};
    submit(s, &request);
    drive(s);
}

static void build(struct schedule *s, uint32_t subject, uint32_t durability,
                  uint32_t work)
{
    struct vsr_member members[NODES];
    fill(members, VSR_MEMBER_FULL);
    const struct vsr_membership membership = {0, members, NODES, 1};
    *s = (struct schedule){.cluster = mem_cluster_create(), .subject = subject};
    for (uint32_t i = 0; i < NODES; i++) {
        struct vsr_options options = mem_options((uint64_t)i + 1, &membership);
        options.durability = durability;
        if (i == subject)
            options.limits.work_per_step = work;
        s->nodes[i] = mem_cluster_add(s->cluster, &options);
    }
    for (uint32_t i = 0; i < NODES; i++)
        tick(s, i);
    settle(s, 0);
    command(s, 0);
}

/* The last record is the one held, and memory hasn't taken it. */
static void waits(const struct schedule *s, uint32_t state)
{
    CHECK(s->held != 0 && s->last.sequence == s->held);
    CHECK(status(s, s->subject).state == state);
}

static void end(struct schedule *s)
{
    mem_cluster_destroy(s->cluster);
}

/* Member 2 is INSTALLED in epoch 1, its promises still on the way, and leads
 * view 1 with member 3. Its NORMAL record waits. */
static void lead_view(struct schedule *s, uint32_t durability)
{
    build(s, SECOND, durability, 128);
    s->traffic = PROMISELESS;
    reconfigure(s, 1, VSR_MEMBER_FULL);
    CHECK(status(s, SECOND).state == VSR_STATE_NORMAL);
    CHECK(status(s, SECOND).epoch == 1);
    CHECK(status(s, SECOND).configuration->phase == VSR_EPOCH_INSTALLED);
    hold(s, 1, VSR_HARD_NORMAL, VSR_EPOCH_INSTALLED);
    s->now += 60;
    tick(s, SECOND);
    tick(s, THIRD);
    drive(s);
    waits(s, VSR_STATE_VIEW_CHANGE);
    CHECK(s->last.view == 1 && s->last.last_normal_view == 1);
}

static void normal_then_steady(uint32_t durability)
{
    struct schedule s;
    lead_view(&s, durability);
    s.traffic = OPEN;
    drive(&s);
    const uint64_t normal = s.held;
    hold(&s, 1, VSR_HARD_NORMAL, VSR_EPOCH_STEADY);
    drive(&s);
    CHECK(s.last.sequence > normal);
    CHECK(s.last.phase == VSR_EPOCH_STEADY);
    CHECK(s.last.state == VSR_HARD_NORMAL);
    CHECK(s.last.view == 1 && s.last.last_normal_view == 1);
    release(&s);
    settle(&s, 1);
    command(&s, 1);
    settle(&s, 1);
    end(&s);
}

static void normal_then_view(uint32_t durability)
{
    struct schedule s;
    lead_view(&s, durability);
    /* Member 3 hears nothing of view 1 and calls for view 2. */
    const uint64_t normal = s.held;
    for (unsigned i = 0; status(&s, THIRD).view < 2; i++) {
        CHECK(i < 32);
        s.now += 10;
        tick(&s, THIRD);
        drive(&s);
    }
    CHECK(status(&s, SECOND).view == 2);
    CHECK(s.last.sequence > normal);
    CHECK(s.last.state == VSR_HARD_VIEW_CHANGE);
    CHECK(s.last.view == 2 && s.last.last_normal_view == 1);
    s.traffic = OPEN;
    release(&s);
    settle(&s, 1);
    command(&s, 1);
    settle(&s, 1);
    end(&s);
}

/* Epoch 1 makes member 3 a witness. Its record of the phase waits. */
static void demote(struct schedule *s, uint32_t durability, uint32_t phase)
{
    const bool steady = phase == VSR_EPOCH_STEADY;
    build(s, THIRD, durability, 128);
    hold(s, 1, VSR_HARD_NORMAL, phase);
    reconfigure(s, 1, VSR_MEMBER_WITNESS);
    waits(s, steady ? VSR_STATE_NORMAL : VSR_STATE_TRANSITIONING);
    CHECK(s->last.role == (steady ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL));
    CHECK(status(s, THIRD).role == VSR_MEMBER_FULL);
    CHECK(status(s, THIRD).configuration->phase ==
          (steady ? VSR_EPOCH_INSTALLED : VSR_EPOCH_TRANSFERRING));
}

static void steady_then_commitment(uint32_t durability)
{
    struct schedule s;
    demote(&s, durability, VSR_EPOCH_STEADY);
    const struct record steady = s.last;
    command(&s, 1);
    advance(&s, 10);
    CHECK(s.last.sequence > steady.sequence);
    CHECK(s.last.committed > steady.committed);
    CHECK(s.last.phase == VSR_EPOCH_STEADY);
    CHECK(s.last.role == VSR_MEMBER_WITNESS);
    CHECK(s.last.state == VSR_HARD_NORMAL);
    release(&s);
    settle(&s, 1);
    end(&s);
}

static void phase_then_epoch(uint32_t durability, uint32_t phase)
{
    struct schedule s;
    demote(&s, durability, phase);
    const struct record first = s.last;
    /* Members 1 and 2 go on to epoch 2, which member 3 learns from START_EPOCH
     * alone, so it has to fence epoch 1. */
    s.traffic = LOGLESS;
    reconfigure(&s, 2, VSR_MEMBER_WITNESS);
    CHECK(status(&s, THIRD).state == VSR_STATE_RECOVERING);
    CHECK(status(&s, THIRD).epoch == 1);
    CHECK(s.last.sequence == first.sequence);

    hold(&s, 1, VSR_HARD_RECOVERING, phase);
    drive(&s);
    CHECK(s.last.sequence > first.sequence);
    CHECK(s.last.epoch == 1 && s.last.state == VSR_HARD_RECOVERING);
    CHECK(s.last.phase == phase);
    CHECK(s.last.role == first.role);

    /* Epoch 2 starts its own phases. */
    hold(&s, 2, VSR_HARD_TRANSITIONING, VSR_EPOCH_TRANSFERRING);
    drive(&s);
    CHECK(s.last.epoch == 2 && s.last.phase == VSR_EPOCH_TRANSFERRING);
    CHECK(s.last.view == 0 && s.last.last_normal_view == 0);
    hold(&s, 2, VSR_HARD_NORMAL, VSR_EPOCH_INSTALLED);
    drive(&s);
    CHECK(s.last.epoch == 2 && s.last.phase == VSR_EPOCH_INSTALLED);
    s.traffic = OPEN;
    release(&s);
    settle(&s, 2);
    CHECK(s.last.phase == VSR_EPOCH_STEADY);
    command(&s, 2);
    settle(&s, 2);
    end(&s);
}

static void steady_then_epoch(uint32_t durability)
{
    phase_then_epoch(durability, VSR_EPOCH_STEADY);
}

static void installed_then_epoch(uint32_t durability)
{
    phase_then_epoch(durability, VSR_EPOCH_INSTALLED);
}

static void recovered_then_epoch(uint32_t durability)
{
    struct schedule s;
    build(&s, SECOND, durability, 128);
    mem_node_flush(s.nodes[SECOND]);
    mem_node_crash(s.nodes[SECOND]);
    CHECK(mem_node_restart(s.nodes[SECOND], (struct vsr_id){2, 2}) == VSR_OK);
    hold(&s, 0, VSR_HARD_NORMAL, VSR_EPOCH_STEADY);
    tick(&s, SECOND);
    drive(&s);
    waits(&s, VSR_STATE_RECOVERING);
    CHECK(s.last.recovery_owed == 0);
    const uint64_t normal = s.held;

    s.traffic = LOGLESS;
    reconfigure(&s, 1, VSR_MEMBER_FULL);
    CHECK(status(&s, SECOND).epoch == 0);
    CHECK(s.last.sequence == normal);
    hold(&s, 0, VSR_HARD_RECOVERING, VSR_EPOCH_STEADY);
    drive(&s);
    CHECK(s.last.sequence > normal);
    CHECK(s.last.epoch == 0 && s.last.state == VSR_HARD_RECOVERING);
    CHECK(s.last.recovery_owed == 0);
    s.traffic = OPEN;
    release(&s);
    settle(&s, 1);
    end(&s);
}

/* Member 3 gets a question of member 1 between the completion that makes
 * its INSTALLED record safe and the poll that takes the phase up. */
static void installed_then_offer(uint32_t durability)
{
    struct schedule s;
    build(&s, THIRD, durability, 1);
    /* Members 1 and 2 install epoch 1 and go to view 1 without member 3. */
    s.cut = THIRD;
    s.traffic = CUT;
    reconfigure(&s, 1, VSR_MEMBER_FULL);
    CHECK(status(&s, SECOND).epoch == 1);
    s.cut = FIRST;
    for (unsigned i = 0; status(&s, SECOND).view == 0; i++) {
        CHECK(i < 32);
        s.now += 10;
        tick(&s, SECOND);
        s.traffic = CUT;
        drive(&s);
    }
    s.cut = THIRD;
    for (unsigned i = 0; status(&s, FIRST).view == 0 ||
                         status(&s, FIRST).state != VSR_STATE_NORMAL ||
                         status(&s, SECOND).state != VSR_STATE_NORMAL;
         i++) {
        CHECK(i < 32);
        s.now += 10;
        tick(&s, FIRST);
        tick(&s, SECOND);
        drive(&s);
    }
    CHECK(status(&s, THIRD).epoch == 0);

    s.traffic = OPEN;
    hold(&s, 1, VSR_HARD_NORMAL, VSR_EPOCH_INSTALLED);
    for (unsigned i = 0; s.held == 0; i++) {
        CHECK(i < 32);
        advance(&s, 10);
    }
    waits(&s, VSR_STATE_TRANSITIONING);
    const struct record installed = s.last;
    CHECK(installed.view != 0);
    CHECK(installed.last_normal_view == installed.view);

    release(&s);
    while (mem_cluster_messages(s.cluster) != 0)
        mem_cluster_drop(s.cluster, 0);
    const struct mem_store *store = mem_node_store(s.nodes[THIRD]);
    for (unsigned i = 0; (durability == VSR_DURABLE
                              ? mem_store_durable(store)
                              : mem_store_readable(store)) < installed.sequence;
         i++) {
        CHECK(i < 64);
        if (!complete(&s, THIRD))
            (void)step(&s, THIRD);
    }
    CHECK(status(&s, THIRD).configuration->phase == VSR_EPOCH_TRANSFERRING);
    const struct vsr_fetch fetch = {
        .nonce = {{1, 1}, 1000}, .max_bytes = 4096, .max_entries = 1};
    const struct vsr_message ask = {
        {1, 1}, 1, installed.view, 1, VSR_MSG_GET_STATE, 0, 0, &fetch};
    const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &ask, 0};
    CHECK(mem_node_event(s.nodes[THIRD], &event).consumed == 1);
    CHECK(status(&s, THIRD).configuration->phase == VSR_EPOCH_TRANSFERRING);
    bool answered = false;
    for (unsigned i = 0; !answered; i++) {
        CHECK(i < 256);
        (void)step(&s, THIRD);
        for (size_t j = 0; j < mem_node_effects(s.nodes[THIRD]); j++) {
            const struct vsr_op *op = mem_node_effect(s.nodes[THIRD], j);
            if (op->type != VSR_OP_SEND ||
                ((const struct vsr_message *)op->data)->type !=
                    VSR_MSG_NEW_STATE)
                continue;
            const struct vsr_state_chunk *chunk =
                ((const struct vsr_message *)op->data)->body;
            CHECK(chunk->state.last_normal_view == installed.view);
            answered = true;
        }
    }
    settle(&s, 1);
    end(&s);
}

/* Member 3 is INSTALLED as a witness of epoch 1, which it joined as a full
 * member, and has to restore a checkpoint. The promises come after it has taken
 * so many steps of that. False once the transfer ended before them. */
static bool steady_and_restore(uint32_t durability, unsigned steps)
{
    struct schedule s;
    build(&s, THIRD, durability, 1);
    s.traffic = PROMISELESS;
    reconfigure(&s, 1, VSR_MEMBER_WITNESS);
    CHECK(status(&s, THIRD).state == VSR_STATE_NORMAL);
    CHECK(status(&s, THIRD).role == VSR_MEMBER_FULL);
    CHECK(status(&s, THIRD).configuration->phase == VSR_EPOCH_INSTALLED);

    /* Members 1 and 2 commit on and take a checkpoint that member 3's log
     * doesn't reach. */
    const struct vsr_status before = status(&s, THIRD);
    while (mem_cluster_messages(s.cluster) != 0)
        mem_cluster_drop(s.cluster, 0);
    s.cut = THIRD;
    s.traffic = CUT;
    for (unsigned i = 0; i < 4; i++)
        command(&s, 1);
    for (uint32_t i = FIRST; i <= SECOND; i++) {
        const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
        CHECK(mem_node_event(s.nodes[i], &hint).consumed == 1);
    }
    drive(&s);
    CHECK(status(&s, FIRST).checkpoint_op > before.committed);

    /* The primary's next COMMIT shows member 3 the gap. */
    s.traffic = PROMISELESS;
    s.now += 10;
    tick(&s, FIRST);
    tick(&s, SECOND);
    for (unsigned taken = 0; taken < steps;) {
        while (complete(&s, FIRST) || step(&s, FIRST) || complete(&s, SECOND) ||
               step(&s, SECOND))
            ;
        const bool moved = deliver(&s);
        if (!step(&s, THIRD) && !complete(&s, THIRD) && !moved) {
            s.now += 5;
            for (uint32_t i = 0; i < NODES; i++)
                tick(&s, i);
        }
        taken++;
    }
    const bool running = status(&s, THIRD).committed == before.committed ||
                         status(&s, THIRD).state != VSR_STATE_NORMAL;
    for (uint32_t i = FIRST; i <= SECOND; i++) {
        const struct vsr_message promise = {{1, 1},
                                            1,
                                            0,
                                            i + 1u,
                                            VSR_MSG_EPOCH_STARTED,
                                            0,
                                            before.configuration->boundary,
                                            NULL};
        const struct vsr_event event = {VSR_EVENT_MESSAGE, 0, 0, &promise, 0};
        for (unsigned attempt = 0;
             mem_node_event(s.nodes[THIRD], &event).consumed == 0; attempt++) {
            CHECK(attempt < 1000);
            watch(&s);
        }
        watch(&s);
    }
    /* STEADY waits as long as it can, for the steps that follow it. */
    hold(&s, 1, ANY_STATE, VSR_EPOCH_STEADY);
    drive(&s);
    CHECK(s.held != 0);
    s.traffic = OPEN;
    release(&s);
    settle(&s, 1);
    CHECK(status(&s, THIRD).role == VSR_MEMBER_WITNESS);
    CHECK(status(&s, THIRD).checkpoint_op > before.committed);
    end(&s);
    return running;
}

static void steady_and_every_restore(uint32_t durability)
{
    unsigned steps = 0;
    while (steady_and_restore(durability, steps))
        steps++;
    CHECK(steps > 8);
}

/* Runs every case, or the one that the argument names. */
int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(uint32_t durability);
        bool replicated; /* Under VSR_REPLICATED alone. */
    } cases[] = {
        {"normal_then_steady", normal_then_steady, false},
        {"normal_then_view", normal_then_view, false},
        {"steady_then_commitment", steady_then_commitment, false},
        {"steady_then_epoch", steady_then_epoch, false},
        {"installed_then_epoch", installed_then_epoch, false},
        {"recovered_then_epoch", recovered_then_epoch, true},
        {"installed_then_offer", installed_then_offer, false},
        {"steady_and_restore", steady_and_every_restore, false},
    };
    bool ran = false;
    CHECK(argc <= 2);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (argc == 2 && strcmp(argv[1], cases[i].name) != 0)
            continue;
        ran = true;
        if (!cases[i].replicated)
            cases[i].run(VSR_DURABLE);
        cases[i].run(VSR_REPLICATED);
    }
    CHECK(ran);
    return 0;
}
