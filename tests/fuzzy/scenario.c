#include "config.h"

#include "fuzzy/scenario.h"

#include "lib/check.h"
#include "lib/memory_cluster.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum {
    MAX_NODES = 9, /* mem_options reserves nine members per configuration. */
    CLIENTS = 8,
    READS = 256,
    EPOCHS = 16,
    COMMAND_CLIENT = 100,
    ADMIN_CLIENT = 200, /* RECONFIGURE requests. */
    CHECK_CLIENT = 201, /* CHECK_EPOCH requests. */
    ROOM_ODDS = 12,     /* One event in so many reports room. */
    SMALL_LOG = 64,     /* Records: the reserve and 16 entries. */
    HEAL_CLIENT = 999
};

struct read_record {
    uint64_t cookie;
    uint64_t min_op;
    uint64_t floor; /* Committed position at admission. */
    uint32_t node;
    uint32_t consistency;
    bool active;
};

/* Full members of an observed epoch, in ID order: primary = full[view % n]. */
struct epoch_record {
    uint64_t epoch;
    uint64_t full[MAX_NODES];
    uint32_t full_count;
    bool used;
};

struct group {
    uint64_t epoch;
    struct vsr_member members[MAX_NODES];
    uint32_t count;
    uint32_t faults;
};

/* `lost` and `owes` mark a replica without its state, and neither can stand in
 * for the other. `lost` says that its disk no longer vouches for the position
 * it reported. A replica that kept its disk can owe a recovery too, and one can
 * go on owing after it has recovered, in a group with no faults to spare. */
struct simulation {
    struct mem_cluster *cluster;
    struct mem_node *nodes[MAX_NODES];
    const struct scenario_source *source;
    struct vsr_options base; /* Limits shared by every node, seed unset. */
    uint64_t seed;
    uint64_t now;
    uint64_t incarnation[MAX_NODES];
    uint64_t requests[CLIENTS];
    size_t replies[MAX_NODES];
    size_t reads_seen[MAX_NODES];
    uint64_t floor[MAX_NODES];     /* Commitment a restart must not lose. */
    uint64_t committed[MAX_NODES]; /* Last observation in this incarnation. */
    uint32_t floor_restart[MAX_NODES];
    uint32_t committed_restart[MAX_NODES];
    bool unrecovered[MAX_NODES]; /* Restarted, recovery not yet finished. */
    bool lost[MAX_NODES];        /* Durable, and without its disk since. */
    bool late[MAX_NODES];        /* Its earlier runs' votes wait; see held. */
    uint64_t skew[MAX_NODES];    /* How far its clock runs ahead of now. */
    bool owes[MAX_NODES];        /* A quorum recovery; see owes_after. */
    uint64_t behind[MAX_NODES];  /* The epoch a late learner that a proposal
                                      named has yet to reach, or 0. */
    bool was_member[MAX_NODES];
    bool named[MAX_NODES];        /* A configuration of this run named it. */
    uint32_t role[MAX_NODES];     /* Genesis or join role. */
    struct group known;           /* Latest membership observed at any node. */
    struct group hint[MAX_NODES]; /* The seed of its run. */
    bool reseeded[MAX_NODES];     /* heal started it again; see cut_off. */
    struct group proposed;
    struct read_record reads[READS];
    struct epoch_record epochs[EPOCHS];
    uint64_t admin_number;
    uint64_t check_number;
    uint64_t check_target;
    uint64_t route;
    uint32_t count;
    uint32_t step;
    uint32_t profile;
    uint32_t durability;
    uint32_t partition;
    uint32_t limited;     /* Bit per replica that hears of its room. */
    uint32_t bounded;     /* Bit per replica whose log has a bound. */
    uint32_t faults_left; /* Remaining injected I/O faults. */
    int crashed;          /* Profiles without HARSH: the one crashed node. */
    bool proposing;
    bool checking;
    bool trace;
    bool healing;
};

static char header[256];

const char *scenario_header(void)
{
    return header;
}

static uint32_t choose(struct simulation *s, uint32_t limit)
{
    uint32_t value;
    CHECK(limit != 0);
    value = s->source->choose(s->source->context, limit);
    CHECK(value < limit);
    return value;
}

static bool flag(const struct simulation *s, uint32_t bit)
{
    return (s->profile & bit) != 0;
}

static void record(const struct simulation *s, const char *kind, uint64_t a,
                   uint64_t b)
{
    if (s->trace)
        fprintf(stderr, "%" PRIu64 " %u %s %" PRIu64 " %" PRIu64 "\n", s->seed,
                s->step, kind, a, b);
}

static struct vsr_status state(struct mem_node *node)
{
    struct vsr_status status;
    vsr_get_status(mem_node_core(node), &status);
    return status;
}

static bool alive(const struct simulation *s, uint32_t index)
{
    return mem_node_alive(s->nodes[index]);
}

static void time_event(struct mem_node *node, uint64_t now)
{
    /* Pending output may consume an entire work quantum before TIME admission. */
    for (unsigned attempt = 0; attempt < 10000; ++attempt) {
        struct mem_step result = mem_node_time(node, now);
        CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
        if (result.consumed == 1)
            return;
    }
    CHECK(false);
}

/* A member's own clock: each may run ahead of the others. */
static uint64_t local_time(const struct simulation *s, uint32_t index)
{
    return s->now + s->skew[index];
}

static void tick(struct simulation *s, uint32_t index)
{
    time_event(s->nodes[index], local_time(s, index));
}

static bool partitioned(const struct simulation *s, uint64_t from, uint64_t to)
{
    return ((s->partition >> (from - 1)) & 1u) !=
           ((s->partition >> (to - 1)) & 1u);
}

/* Membership bookkeeping. */

/* The members stay the group's. */
static struct vsr_membership membership_of(const struct group *group)
{
    return (struct vsr_membership){group->epoch, group->members, group->count,
                                   group->faults};
}

static const struct vsr_member *group_member(const struct group *group,
                                             uint64_t id)
{
    for (uint32_t i = 0; i < group->count; ++i)
        if (group->members[i].id == id)
            return &group->members[i];
    return NULL;
}

static bool removed(const struct simulation *s, uint32_t index)
{
    return s->was_member[index] && group_member(&s->known, index + 1) == NULL;
}

static bool learner(const struct simulation *s, uint32_t index)
{
    return !s->was_member[index];
}

static bool names(const struct vsr_membership *membership, uint64_t id)
{
    for (uint32_t i = 0; i < membership->count; ++i)
        if (membership->members[i].id == id)
            return true;
    return false;
}

/* Whether a replica in this state ran on a configuration that names it. While it
 * starts, its configuration may still be the seed, which its store overrules. */
static bool named_now(const struct vsr_status *current, uint64_t id)
{
    const struct vsr_epoch *own = current->configuration;
    if (own == NULL || current->state == VSR_STATE_STARTING)
        return false;
    return names(own->current, id) ||
           (own->previous != NULL && names(own->previous, id));
}

static void adopt(struct simulation *s, const struct vsr_membership *membership)
{
    if (membership->epoch <= s->known.epoch && s->known.count != 0)
        return;
    CHECK(membership->count <= MAX_NODES);
    s->known.epoch = membership->epoch;
    s->known.count = membership->count;
    s->known.faults = membership->faults;
    for (uint32_t i = 0; i < membership->count; ++i) {
        s->known.members[i] = membership->members[i];
        CHECK(membership->members[i].id >= 1 &&
              membership->members[i].id <= s->count);
        s->was_member[membership->members[i].id - 1] = true;
    }
}

static void remember_epoch(struct simulation *s,
                           const struct vsr_membership *membership)
{
    struct epoch_record *slot = NULL;
    for (uint32_t i = 0; i < EPOCHS; ++i) {
        if (s->epochs[i].used && s->epochs[i].epoch == membership->epoch)
            return;
        if (slot == NULL || !s->epochs[i].used ||
            (slot->used && s->epochs[i].epoch < slot->epoch))
            slot = &s->epochs[i];
    }
    slot->used = true;
    slot->epoch = membership->epoch;
    slot->full_count = 0;
    for (uint32_t i = 0; i < membership->count; ++i)
        if (membership->members[i].role == VSR_MEMBER_FULL)
            slot->full[slot->full_count++] = membership->members[i].id;
}

static const struct epoch_record *epoch_lookup(const struct simulation *s,
                                               uint64_t epoch)
{
    for (uint32_t i = 0; i < EPOCHS; ++i)
        if (s->epochs[i].used && s->epochs[i].epoch == epoch)
            return &s->epochs[i];
    return NULL;
}

/* A learner has settled what it owed (protocol.md "Restart and persistence")
 * once its durable store says so: a crash then loses nothing of it. */
static bool settled(const struct simulation *s, uint32_t index,
                    const struct vsr_status *current)
{
    const struct mem_store *store = mem_node_store(s->nodes[index]);
    const struct vsr_recovered *durable =
        mem_store_recovered(store, mem_store_durable(store));
    return s->durability == VSR_DURABLE &&
           current->state == VSR_STATE_WARMING && durable != NULL &&
           durable->hard.recovery_owed == 0;
}

/* Learn memberships and recovery progress from every live node. */
static void observe(struct simulation *s)
{
    for (uint32_t i = 0; i < s->count; ++i) {
        struct vsr_status current;
        if (!alive(s, i))
            continue;
        current = state(s->nodes[i]);
        if (named_now(&current, i + 1))
            s->named[i] = true;
        /* While it starts, its epoch may still be the seed's. */
        if (current.state != VSR_STATE_STARTING &&
            current.epoch >= s->behind[i])
            s->behind[i] = 0;
        if (current.state == VSR_STATE_NORMAL)
            s->late[i] = false;
        if (current.configuration != NULL) {
            remember_epoch(s, current.configuration->current);
            if (current.configuration->previous != NULL)
                remember_epoch(s, current.configuration->previous);
            adopt(s, current.configuration->current);
        }
        if (current.state == VSR_STATE_NORMAL &&
            current.configuration->current->faults != 0)
            s->owes[i] = false;
        if (settled(s, i, &current))
            s->owes[i] = false;
        CHECK(current.restart >= s->committed_restart[i]);
        if (current.restart == s->committed_restart[i])
            CHECK(current.committed >= s->committed[i]);
        s->committed_restart[i] = current.restart;
        s->committed[i] = current.committed;
        if (s->unrecovered[i]) {
            /* A replicated restart that learns a later epoch passes through
             * TRANSITIONING with nothing restored: a quorum recovery there,
             * or one donor's history, is still to come. So does a durable one
             * that owes a recovery, but without late votes that one counts as
             * recovered, or other seeds' schedules would change. */
            if (current.state == VSR_STATE_STARTING ||
                current.state == VSR_STATE_RECOVERING ||
                current.state == VSR_STATE_WARMING ||
                (current.state == VSR_STATE_TRANSITIONING &&
                 (s->durability == VSR_REPLICATED ||
                  (flag(s, SCENARIO_LATE_VOTES) && s->owes[i]))))
                continue;
            s->unrecovered[i] = false;
            s->lost[i] = false;
            /* A durable restart restores the persisted commitment; quorum
             * recovery restores at least what f + 1 other members knew
             * committed at the crash (see quorum_known). */
            if (group_member(&s->known, i + 1) != NULL &&
                current.state != VSR_STATE_RETIRED) {
                CHECK(current.restart >= s->floor_restart[i]);
                if (current.restart == s->floor_restart[i])
                    CHECK(current.committed >= s->floor[i]);
            }
        }
    }
}

/* Reads. */

static struct read_record *read_find(struct simulation *s, uint64_t cookie)
{
    for (uint32_t i = 0; i < READS; ++i)
        if (s->reads[i].active && s->reads[i].cookie == cookie)
            return &s->reads[i];
    return NULL;
}

static void issue_read(struct simulation *s, uint32_t index,
                       uint32_t consistency, uint64_t min_op)
{
    struct mem_node *node = s->nodes[index];
    struct vsr_status current = state(node);
    const struct vsr_read_barrier read = {min_op, local_time(s, index) + 30,
                                          consistency, 0};
    const struct vsr_event input = {VSR_EVENT_READ, 0, ++s->route, &read, 1};
    struct read_record *slot = &s->reads[0];
    struct mem_step result;
    for (uint32_t i = 0; i < READS; ++i) {
        if (!s->reads[i].active) {
            slot = &s->reads[i];
            break;
        }
        if (s->reads[i].cookie < slot->cookie)
            slot = &s->reads[i];
    }
    record(s, "read", index, s->route);
    result = mem_node_event(node, &input);
    CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
    if (result.consumed == 0)
        return;
    *slot = (struct read_record){s->route, min_op,      current.committed,
                                 index,    consistency, true};
}

static void check_fence(struct simulation *s, uint32_t index,
                        const struct vsr_read_fence *fence)
{
    struct read_record *read = read_find(s, fence->cookie);
    if (read == NULL)
        return;
    CHECK(read->node == index);
    CHECK(fence->applied >= read->min_op);
    if (read->consistency == VSR_READ_LINEARIZABLE) {
        const struct epoch_record *epoch = epoch_lookup(s, fence->epoch);
        struct vsr_status current = state(s->nodes[index]);
        CHECK(fence->applied >= read->floor);
        /* A linearizable fence is granted only by the primary of the view
         * that confirmed it, whatever happened to leadership afterwards. */
        if (current.epoch == fence->epoch && current.view == fence->view)
            CHECK(current.primary == index + 1);
        if (epoch != NULL) {
            CHECK(epoch->full_count != 0);
            CHECK(epoch->full[fence->view % epoch->full_count] == index + 1);
        }
    }
    read->active = false;
}

/* Replies of the administrative clients. */

static void admin_reply(struct simulation *s, const struct vsr_reply *reply)
{
    if (!s->proposing || reply->request.number != s->admin_number)
        return;
    record(s, "reconfigure_reply", reply->status, reply->primary);
    switch (reply->status) {
    case VSR_REPLY_OK: {
        const struct vsr_membership membership = {
            s->proposed.epoch, s->proposed.members, s->proposed.count,
            s->proposed.faults};
        record(s, "reconfigured", s->proposed.epoch, reply->op);
        adopt(s, &membership);
        s->proposing = false;
        break;
    }
    case VSR_REPLY_INVALID:
    case VSR_REPLY_LIMIT:
    case VSR_REPLY_STALE_REQUEST:
        record(s, "rejected", s->proposed.epoch, reply->status);
        s->proposing = false;
        break;
    case VSR_REPLY_NEW_EPOCH:
        if (reply->membership != NULL)
            adopt(s, reply->membership);
        break;
    default:
        break;
    }
}

static void check_reply(struct simulation *s, const struct vsr_reply *reply)
{
    if (!s->checking || reply->request.number != s->check_number)
        return;
    record(s, "check_epoch_reply", reply->status, reply->primary);
    switch (reply->status) {
    case VSR_REPLY_OK:
        CHECK(reply->flags == VSR_REPLY_EXECUTED);
        CHECK(reply->result.data.size == 0 && reply->result.code == 0);
        /* Success certifies handoff into the target: nobody alive can still
         * be steady in an earlier epoch as a current member. */
        for (uint32_t i = 0; i < s->count; ++i) {
            struct vsr_status current;
            if (!alive(s, i) || group_member(&s->known, i + 1) == NULL)
                continue;
            current = state(s->nodes[i]);
            if (current.state == VSR_STATE_NORMAL &&
                current.configuration != NULL &&
                current.configuration->phase == VSR_EPOCH_STEADY)
                CHECK(current.epoch >= s->check_target);
        }
        record(s, "certified", s->check_target, reply->op);
        s->checking = false;
        break;
    case VSR_REPLY_INVALID:
    case VSR_REPLY_LIMIT:
    case VSR_REPLY_STALE_REQUEST:
        record(s, "uncertified", s->check_target, reply->status);
        s->checking = false;
        break;
    case VSR_REPLY_NEW_EPOCH:
        if (reply->membership != NULL)
            adopt(s, reply->membership);
        break;
    default:
        break;
    }
}

/* Safety checks after every action. */

static void check(struct simulation *s)
{
    mem_cluster_check(s->cluster);
    for (uint32_t i = 0; i < s->count; ++i) {
        if (alive(s, i)) {
            const struct vsr_status current = state(s->nodes[i]);
            if (current.failure.code != VSR_FAILURE_NONE)
                fprintf(stderr,
                        "seed=%" PRIu64
                        " step=%u node=%u failure=%u effect=%u id=%" PRIu64
                        " status=%d view=%" PRIu64 " commit=%" PRIu64
                        " apply=%" PRIu64 "\n",
                        s->seed, s->step, i + 1, current.failure.code,
                        current.failure.operation_type,
                        current.failure.operation, current.failure.status,
                        current.view, current.committed, current.applied);
            CHECK(current.failure.code == VSR_FAILURE_NONE);
        }
        for (; s->replies[i] < mem_node_replies(s->nodes[i]); ++s->replies[i]) {
            uint64_t route;
            const struct vsr_reply *reply =
                mem_node_reply(s->nodes[i], s->replies[i], &route);
            /* Only a host that reports room can run out of it. */
            CHECK(reply->status != VSR_REPLY_LIMIT || flag(s, SCENARIO_ROOM));
            if (reply->request.client.hi == ADMIN_CLIENT) {
                admin_reply(s, reply);
                continue;
            }
            if (reply->request.client.hi == CHECK_CLIENT) {
                check_reply(s, reply);
                continue;
            }
            if (reply->request.client.hi == 0 &&
                reply->request.client.lo == 0) {
                struct read_record *read = read_find(s, route);
                if (read != NULL)
                    read->active = false;
                continue;
            }
            if (reply->status != VSR_REPLY_OK ||
                reply->flags != VSR_REPLY_EXECUTED ||
                reply->request.client.hi != COMMAND_CLIENT ||
                reply->request.client.lo >= CLIENTS)
                continue;
            uint32_t client = (uint32_t)reply->request.client.lo;
            CHECK(reply->request.number <= s->requests[client]);
            if (reply->request.number == s->requests[client])
                ++s->requests[client];
        }
        for (; s->reads_seen[i] < mem_node_reads(s->nodes[i]);
             ++s->reads_seen[i])
            check_fence(s, i, mem_node_read(s->nodes[i], s->reads_seen[i]));
    }
    /* Two NORMAL members of the same epoch and view agree on the primary. */
    for (uint32_t i = 0; i < s->count; ++i) {
        struct vsr_status a;
        if (!alive(s, i))
            continue;
        a = state(s->nodes[i]);
        if (a.state != VSR_STATE_NORMAL)
            continue;
        for (uint32_t j = i + 1; j < s->count; ++j) {
            struct vsr_status b;
            if (!alive(s, j))
                continue;
            b = state(s->nodes[j]);
            if (b.state == VSR_STATE_NORMAL && b.epoch == a.epoch &&
                b.view == a.view)
                CHECK(a.primary == b.primary);
        }
    }
    observe(s);
}

/* Actions. */

static void submit(struct simulation *s, uint32_t index, uint32_t client)
{
    unsigned char bytes[32];
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = (unsigned char)((s->requests[client] + client + i) & 255u);
    uint32_t split = 1 + choose(s, 31);
    struct vsr_span spans[2] = {{bytes, split},
                                {bytes + split, sizeof(bytes) - split}};
    struct vsr_blob body = {spans, sizeof(bytes), 2, 0};
    struct vsr_request request = {
        {{COMMAND_CLIENT, client}, s->requests[client]},
        0,
        VSR_REQUEST_COMMAND,
        0,
        &body};
    struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++s->route, &request, 1};
    record(s, "request", index, client);
    struct mem_step result = mem_node_event(s->nodes[index], &event);
    CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
}

/* Whether a replica that restarts may have voted and forgotten it, so that it
 * votes again only after a quorum recovery (protocol.md "Restart and
 * persistence"): no store that it can trust survived, or its own group is in
 * the middle of one. A learner owes it through every epoch that doesn't name
 * it, until it settles it there (see settled). Only reconfiguration makes this
 * differ from unrecovered. */
static bool owes_after(const struct simulation *s, uint32_t index)
{
    const struct mem_store *store = mem_node_store(s->nodes[index]);
    const struct vsr_recovered *durable =
        mem_store_recovered(store, mem_store_durable(store));
    if (s->durability == VSR_REPLICATED || durable == NULL)
        return true;
    if (durable->hard.state != VSR_HARD_RECOVERING)
        return false;
    return names(durable->hard.epoch->current, index + 1);
}

/* The host starts a replica again with the group it knows as the seed
 * (vsr-api.md "Initialization"). */
static void restart(struct simulation *s, uint32_t index)
{
    const struct vsr_membership seed = membership_of(&s->known);
    if (flag(s, SCENARIO_MEMBERSHIP) && owes_after(s, index))
        s->owes[index] = true;
    ++s->incarnation[index];
    s->hint[index] = s->known;
    mem_node_seed(s->nodes[index], &seed);
    CHECK(mem_node_restart(s->nodes[index],
                           (struct vsr_id){index + 1, s->incarnation[index]}) ==
          VSR_OK);
    s->unrecovered[index] = true;
    s->named[index] = false; /* What its store says, it runs on again. */
    s->committed[index] = 0;
    s->committed_restart[index] = 0;
    tick(s, index);
    s->crashed = -1;
    record(s, "restart", index, s->incarnation[index]);
}

/* Commitment a replicated-mode restart of this member must not lose. Nothing
 * local survives such a restart: quorum recovery installs the highest-view
 * primary's history, whose commitment is the maximum a view-change or recovery
 * quorum knows (protocol.md "Preparation and view change", "Restart and
 * persistence"). A position only this member had learned committed (a primary
 * commits first; a backup learns from a COMMIT the others may not have
 * received) can lie outside every later quorum: the entries survive in the
 * selected history and are re-proposed and re-committed in the next view, but
 * the counter restarts below the pre-crash value. Every quorum intersects any
 * f + 1 members, so the floor is the highest position that at least f + 1
 * other members of the known group, alive and recovered, report committed.
 * mem_cluster_check separately keeps the committed entries of every
 * incarnation and compares them across nodes. */
static uint64_t quorum_known(struct simulation *s, uint32_t index,
                             uint32_t number)
{
    uint64_t values[MAX_NODES];
    uint32_t count = 0;
    uint32_t needed = s->known.faults + 1;
    for (uint32_t i = 0; i < s->count; ++i) {
        if (i == index || !alive(s, i) || s->unrecovered[i] || s->owes[i] ||
            group_member(&s->known, i + 1) == NULL)
            continue;
        const struct vsr_status current = state(s->nodes[i]);
        if (current.restart == number)
            values[count++] = current.committed;
    }
    if (count < needed)
        return 0;
    /* Sort descending; the needed-th highest is known by needed members. */
    for (uint32_t i = 1; i < count; ++i)
        for (uint32_t j = i; j > 0 && values[j - 1] < values[j]; --j) {
            uint64_t swap = values[j - 1];
            values[j - 1] = values[j];
            values[j] = swap;
        }
    for (uint32_t rank = 1; rank <= count; ++rank)
        if (rank == needed)
            return values[rank - 1];
    return 0;
}

/* A durable member that loses its disk too stands where a replicated one does:
 * its recovery owes only what f + 1 others know, whatever its disk had told it
 * before. */
static void take_down(struct simulation *s, uint32_t index, bool lose)
{
    struct mem_node *node = s->nodes[index];
    const bool durable = s->durability == VSR_DURABLE;
    const bool gone = s->lost[index];
    uint64_t floor = 0;
    uint32_t number = state(node).restart;
    if (durable && !lose && !gone) {
        struct mem_store *store = mem_node_store(node);
        const struct vsr_recovered *recovered =
            mem_store_recovered(store, mem_store_durable(store));
        if (recovered != NULL) {
            floor = recovered->hard.committed;
            number = VSR_VIEW_RESTART(recovered->hard.last_normal_view);
        }
    } else if (!gone) {
        floor = quorum_known(s, index, number);
    }
    if (!gone && (number > s->floor_restart[index] ||
                  (number == s->floor_restart[index] &&
                   (floor > s->floor[index] || lose)))) {
        s->floor_restart[index] = number;
        s->floor[index] = floor;
    }
    mem_node_crash(node);
    if (lose) {
        mem_node_lose_disk(node);
        s->lost[index] = true;
    }
    s->unrecovered[index] = true;
    s->late[index] = flag(s, SCENARIO_LATE_VOTES);
    record(s, lose ? "lose_disk" : "crash", index, 0);
}

/* With late votes a durable member keeps its disk one time in kept only. */
static void crash(struct simulation *s, uint32_t index, uint32_t kept)
{
    take_down(s, index,
              s->durability == VSR_DURABLE && flag(s, SCENARIO_LATE_VOTES) &&
                  choose(s, kept) != 0);
}

/* A learner that isn't in the epoch that a proposal made now would end. It may
 * know only members that have retired, so it may never hear of the handoff
 * (docs/design/decisions/late-learner-counts-as-unavailable.md). */
static bool late_learner(const struct simulation *s, uint32_t index)
{
    return alive(s, index) && learner(s, index) &&
           state(s->nodes[index]).epoch < s->known.epoch;
}

/* What a replica of a group takes from that group's failure budget, once,
 * whatever the reasons. A late learner that a proposal named counts until it
 * has reached the epoch which that proposal ends: from then on it knows the
 * members that announce the next one, as every other learner there does. */
static bool unavailable(const struct simulation *s, uint32_t index)
{
    return !alive(s, index) || s->unrecovered[index] || s->owes[index] ||
           s->behind[index] != 0;
}

/* At most f members of every configuration that may still need them can be
 * unavailable at once. Successive restarts do not reset that budget: only
 * finished recovery does. A late learner may crash, as it counts already. */
static bool crash_allowed(struct simulation *s, uint32_t index)
{
    bool relevant[MAX_NODES] = {false};
    uint32_t faults = UINT32_MAX;
    uint32_t count = 0;
    const struct group *groups[2] = {&s->known, &s->proposed};
    for (uint32_t g = 0; g < (s->proposing ? 2u : 1u); ++g) {
        for (uint32_t i = 0; i < groups[g]->count; ++i)
            relevant[groups[g]->members[i].id - 1] = true;
        if (groups[g]->faults < faults)
            faults = groups[g]->faults;
    }
    for (uint32_t i = 0; i < s->count; ++i) {
        struct vsr_status current;
        const struct vsr_membership *memberships[2];
        if (!alive(s, i))
            continue;
        current = state(s->nodes[i]);
        if (current.configuration == NULL)
            continue;
        memberships[0] = current.configuration->current;
        memberships[1] = current.configuration->phase == VSR_EPOCH_STEADY
                             ? NULL
                             : current.configuration->previous;
        for (uint32_t m = 0; m < 2; ++m) {
            if (memberships[m] == NULL)
                continue;
            for (uint32_t j = 0; j < memberships[m]->count; ++j) {
                CHECK(memberships[m]->members[j].id >= 1 &&
                      memberships[m]->members[j].id <= s->count);
                relevant[memberships[m]->members[j].id - 1] = true;
            }
            if (memberships[m]->faults < faults)
                faults = memberships[m]->faults;
        }
    }
    if (!relevant[index] || s->unrecovered[index] || s->behind[index] != 0 ||
        (s->owes[index] &&
         state(s->nodes[index]).state == VSR_STATE_RECOVERING))
        return true;
    for (uint32_t i = 0; i < s->count; ++i)
        if (relevant[i] && unavailable(s, i))
            ++count;
    return count < faults;
}

static bool restartable(const struct simulation *s, uint32_t index)
{
    /* A removed member that lost its state has no group left to recover from;
     * the model treats it as stopped. */
    return (s->durability == VSR_DURABLE && !s->lost[index]) ||
           !removed(s, index);
}

static void harsh(struct simulation *s, uint32_t index)
{
    uint32_t down[MAX_NODES];
    uint32_t count = 0;
    for (uint32_t i = 0; i < s->count; ++i)
        if (!alive(s, i) && restartable(s, i))
            down[count++] = i;
    if (count != 0 && choose(s, 2) == 0) {
        restart(s, down[choose(s, count)]);
        return;
    }
    if (alive(s, index) && crash_allowed(s, index))
        crash(s, index, 2);
}

/* Late votes: SCENARIO_LATE_VOTES.
 *
 * The loss that votes confirmed in rounds prevent (protocol.md "Messages from
 * before a crash") needs a member that votes for a view, loses its state,
 * recovers below that view and commits there, and only then its vote. Chance
 * alone hardly ever lines that up, so one event in LATE_ODDS takes the next
 * step towards it. Every such step is one that the network, the clocks or the
 * failure budget allow. */
enum {
    LATE_ODDS = 3,   /* One event in this many takes such a step. */
    FAIR_ROUNDS = 8, /* Rounds of fair progress a step may take. */
    RETRY_ODDS = 8,  /* One step in this many lets a retry expire. */
    KEPT_ODDS = 8    /* One crash of a step in this many keeps the disk. */
};

/* The run of its sender that a view-change message is of, or NULL for any
 * other message. */
static const struct vsr_id *vote_run(const struct vsr_message *message)
{
    if (message->type == VSR_MSG_START_VIEW_CHANGE) {
        const struct vsr_nonce *call = message->body;
        return &call->incarnation;
    }
    if (message->type == VSR_MSG_DO_VIEW_CHANGE) {
        const struct vsr_recovery *vote = message->body;
        return &vote->state->revision.incarnation;
    }
    return NULL;
}

static bool earlier_run(const struct simulation *s,
                        const struct vsr_message *message)
{
    const struct vsr_id *run = vote_run(message);
    return run != NULL && run->lo != s->incarnation[message->from - 1];
}

/* A view-change message of a run that ended stays in flight until its sender
 * is NORMAL again, perhaps in a lower view. */
static bool held(const struct simulation *s, const struct vsr_message *message)
{
    const uint32_t from = (uint32_t)message->from - 1;
    return s->late[from] && vote_run(message) != NULL &&
           (!alive(s, from) || earlier_run(s, message));
}

/* Chooses among the messages that aren't held; false when there is none. */
static bool choose_message(struct simulation *s, size_t *message)
{
    const size_t count = mem_cluster_messages(s->cluster);
    size_t free = count;
    size_t index;
    for (size_t i = 0; i < count; ++i)
        free -= held(s, mem_cluster_message(s->cluster, i, NULL)) ? 1 : 0;
    if (free == 0)
        return false;
    CHECK(free <= UINT32_MAX);
    index = choose(s, (uint32_t)free);
    for (size_t i = 0; i <= index; ++i)
        index += held(s, mem_cluster_message(s->cluster, i, NULL)) ? 1 : 0;
    *message = index;
    return true;
}

/* Whether a quorum without this member is NORMAL below a view, its primary
 * included: a member that loses its state can then come back below the view. */
static bool quorum_below(const struct simulation *s, uint32_t without,
                         uint64_t view)
{
    uint32_t below = 0;
    bool led = false;
    for (uint32_t i = 0; i < s->count; ++i) {
        struct vsr_status current;
        if (i == without || !alive(s, i))
            continue;
        current = state(s->nodes[i]);
        if (current.state != VSR_STATE_NORMAL || current.view >= view)
            continue;
        ++below;
        led = led || current.primary == i + 1;
    }
    return led && below >= s->known.count - s->known.faults;
}

/* A crash of this member leaves a message of its view behind and can take the
 * member below it: its vote is in flight, or its call where it leads the view.
 * With calls, a call for another member's view counts too. */
static bool leaves_vote(const struct simulation *s, uint32_t index, bool calls)
{
    const struct vsr_status current = state(s->nodes[index]);
    for (size_t i = 0; i < mem_cluster_messages(s->cluster); ++i) {
        const struct vsr_message *message =
            mem_cluster_message(s->cluster, i, NULL);
        if (vote_run(message) != NULL && message->from == index + 1 &&
            message->view == current.view && !earlier_run(s, message) &&
            (message->type == VSR_MSG_DO_VIEW_CHANGE ||
             current.primary == index + 1 || calls))
            return quorum_below(s, index, current.view);
    }
    return false;
}

/* A vote of an earlier run whose sender is NORMAL again below it, and which
 * its receiver is not past yet. */
static bool late_vote(const struct simulation *s,
                      const struct vsr_message *message, uint32_t to)
{
    const uint32_t from = (uint32_t)message->from - 1;
    struct vsr_status sender;
    if (message->type != VSR_MSG_DO_VIEW_CHANGE || !earlier_run(s, message) ||
        !alive(s, from) || !alive(s, to))
        return false;
    sender = state(s->nodes[from]);
    return sender.state == VSR_STATE_NORMAL && sender.epoch == message->epoch &&
           sender.view < message->view &&
           state(s->nodes[to]).view <= message->view;
}

/* Every member completes an effect and gets a message. While a quorum is
 * NORMAL, view-change messages are left to the ordinary draws. */
static void fair_rounds(struct simulation *s)
{
    for (uint32_t round = 0; round < FAIR_ROUNDS * s->count; ++round) {
        const uint32_t index = round % s->count;
        struct mem_node *node = s->nodes[index];
        size_t count;
        if (!alive(s, index))
            continue;
        (void)mem_node_event(node, NULL);
        count = mem_node_effects(node);
        CHECK(count <= UINT32_MAX);
        if (count != 0)
            (void)mem_node_complete(node, choose(s, (uint32_t)count),
                                    VSR_IO_OK);
        const bool settled = quorum_below(s, MAX_NODES, UINT64_MAX);
        for (size_t i = 0; i < mem_cluster_messages(s->cluster); ++i) {
            uint64_t to;
            const struct vsr_message *message =
                mem_cluster_message(s->cluster, i, &to);
            if (to != index + 1 || held(s, message) ||
                (settled && vote_run(message) != NULL) ||
                partitioned(s, message->from, to))
                continue;
            (void)mem_cluster_deliver(s->cluster, i);
            break;
        }
    }
}

/* This member's clock alone runs ahead. */
static void run_ahead(struct simulation *s, uint32_t index, uint64_t time)
{
    s->skew[index] += time;
    record(s, "ahead", index, local_time(s, index));
    tick(s, index);
}

/* The member that would lead the view after some member's times out alone. */
static void time_out(struct simulation *s)
{
    uint32_t index = choose(s, s->count);
    if (alive(s, index)) {
        const struct vsr_status current = state(s->nodes[index]);
        const struct epoch_record *epoch = epoch_lookup(s, current.epoch);
        if (epoch != NULL && epoch->full_count != 0)
            index =
                (uint32_t)epoch->full[(current.view + 1) % epoch->full_count] -
                1;
    }
    if (alive(s, index))
        run_ahead(s, index, s->base.view_timeout_ns);
}

/* The network loses the calls that would leave no quorum below their view.
 * Returns whether another call is on its way to a member below its view. */
static bool lose_calls(struct simulation *s)
{
    bool calls = false;
    for (size_t i = mem_cluster_messages(s->cluster); i > 0; --i) {
        uint64_t to;
        const struct vsr_message *message =
            mem_cluster_message(s->cluster, i - 1, &to);
        struct vsr_status target;
        if (message->type != VSR_MSG_START_VIEW_CHANGE || held(s, message) ||
            !alive(s, (uint32_t)to - 1))
            continue;
        target = state(s->nodes[to - 1]);
        if (target.state != VSR_STATE_NORMAL || target.view >= message->view ||
            !quorum_below(s, MAX_NODES, message->view))
            continue;
        if (quorum_below(s, (uint32_t)to - 1, message->view)) {
            calls = true;
            continue;
        }
        record(s, "lose_call", i - 1, 0);
        mem_cluster_drop(s->cluster, i - 1);
    }
    return calls;
}

/* A late vote is in flight: its receiver enters its view, and the members
 * below commit what the vote doesn't know of. */
static bool overtake(struct simulation *s)
{
    for (size_t i = 0; i < mem_cluster_messages(s->cluster); ++i) {
        uint64_t to;
        uint64_t primary;
        const struct vsr_message *message =
            mem_cluster_message(s->cluster, i, &to);
        if (!late_vote(s, message, (uint32_t)to - 1))
            continue;
        if (state(s->nodes[to - 1]).view < message->view) {
            run_ahead(s, (uint32_t)to - 1, s->base.view_timeout_ns);
            return true;
        }
        primary = state(s->nodes[message->from - 1]).primary;
        if (primary != 0 && alive(s, (uint32_t)primary - 1))
            submit(s, (uint32_t)primary - 1, choose(s, CLIENTS));
        (void)lose_calls(s);
        fair_rounds(s);
        return true;
    }
    return false;
}

static void late_votes_step(struct simulation *s)
{
    uint32_t down[MAX_NODES], recovering[MAX_NODES];
    uint32_t changing[MAX_NODES], voted[MAX_NODES];
    uint32_t downs = 0, recoveries = 0, changes = 0, votes = 0;
    /* With f > 1 a vote may rest on a call of an earlier run. */
    const bool calls = s->known.faults > 1 && choose(s, 4) == 0;
    for (uint32_t i = 0; i < s->count; ++i) {
        if (!alive(s, i)) {
            if (restartable(s, i))
                down[downs++] = i;
            continue;
        }
        if (s->unrecovered[i])
            recovering[recoveries++] = i;
        else if (state(s->nodes[i]).state == VSR_STATE_VIEW_CHANGE)
            changing[changes++] = i;
        if (leaves_vote(s, i, calls) && crash_allowed(s, i))
            voted[votes++] = i;
    }
    if (downs != 0) {
        restart(s, down[choose(s, downs)]);
        return;
    }
    if (recoveries == 0 && overtake(s))
        return;
    if (votes != 0) {
        crash(s, voted[choose(s, votes)], KEPT_ODDS);
        return;
    }
    const bool called = lose_calls(s);
    if (recoveries + changes == 0) {
        if (!called)
            time_out(s);
    } else if (choose(s, RETRY_ODDS) == 0) {
        /* Seldom, because a retry voids the answers still on their way. */
        if (changes != 0)
            run_ahead(s, changing[choose(s, changes)], s->base.retry_ns);
        else if (quorum_below(s, MAX_NODES, UINT64_MAX))
            run_ahead(s, recovering[choose(s, recoveries)], s->base.retry_ns);
        else
            time_out(s);
    }
    fair_rounds(s);
}

static void read_before(struct simulation *s, uint32_t index)
{
    uint32_t consistency = choose(s, 2);
    uint32_t target = index;
    if (consistency == VSR_READ_LINEARIZABLE) {
        for (uint32_t i = 0; i < s->count; ++i) {
            if (!alive(s, i))
                continue;
            struct vsr_status current = state(s->nodes[i]);
            if (current.state == VSR_STATE_NORMAL && current.primary == i + 1) {
                target = i;
                break;
            }
        }
    }
    if (!alive(s, target))
        return;
    issue_read(s, target, consistency,
               choose(s, 2) == 0 ? 0 : state(s->nodes[target]).committed);
}

static bool retryable(uint32_t type)
{
    return type == VSR_OP_LOAD || type == VSR_OP_SNAPSHOT_CAPTURE ||
           type == VSR_OP_SNAPSHOT_FETCH || type == VSR_OP_SNAPSHOT_SYNC ||
           type == VSR_OP_SNAPSHOT_DROP || type == VSR_OP_RECLAIM;
}

/* The host stands in for a transport that cannot reach a stopped peer. */
static bool send_to_dead(const struct simulation *s, const struct vsr_op *op)
{
    if (op->type != VSR_OP_SEND)
        return false;
    CHECK(op->arg >= 1 && op->arg <= s->count);
    return !alive(s, (uint32_t)(op->arg - 1));
}

static void spawn_learner(struct simulation *s)
{
    const struct vsr_membership seed = membership_of(&s->known);
    struct vsr_options options = s->base;
    uint32_t index = s->count;
    uint32_t role;
    if (index >= MAX_NODES)
        return;
    role = choose(s, 2) == 0 ? VSR_MEMBER_FULL : VSR_MEMBER_WITNESS;
    options.replica = index + 1;
    options.incarnation = (struct vsr_id){index + 1, 1};
    options.seed = &seed;
    options.start_mode = VSR_START_JOIN;
    options.join_role = role;
    options.limits.client_cache_entries = 1 + choose(s, 4);
    options.limits.work_per_step = 1 + choose(s, 16);
    s->nodes[index] = mem_cluster_add(s->cluster, &options);
    s->incarnation[index] = 1;
    s->role[index] = role;
    s->hint[index] = s->known;
    s->count = index + 1;
    mem_node_output_capacity(s->nodes[index], 1 + choose(s, 4));
    tick(s, index);
    record(s, "learner", index, role);
}

static bool warmed(struct simulation *s, uint32_t index)
{
    struct vsr_status current;
    if (!alive(s, index) || !learner(s, index))
        return false;
    current = state(s->nodes[index]);
    return current.state == VSR_STATE_WARMING &&
           current.configuration != NULL &&
           current.configuration->phase == VSR_EPOCH_STEADY;
}

static void group_insert(struct group *group, struct vsr_member member)
{
    uint32_t i = group->count;
    CHECK(i < MAX_NODES);
    while (i > 0 && group->members[i - 1].id > member.id) {
        group->members[i] = group->members[i - 1];
        --i;
    }
    group->members[i] = member;
    ++group->count;
}

static void group_remove(struct group *group, uint32_t index)
{
    for (uint32_t i = index + 1; i < group->count; ++i)
        group->members[i - 1] = group->members[i];
    --group->count;
}

static uint32_t group_full(const struct group *group)
{
    uint32_t full = 0;
    for (uint32_t i = 0; i < group->count; ++i)
        full += group->members[i].role == VSR_MEMBER_FULL ? 1 : 0;
    return full;
}

/* Keep n >= 2f + 1 and at least f + 1 full members; false if no full member. */
static bool group_valid(struct group *group)
{
    uint32_t full = group_full(group);
    if (group->count == 0 || full == 0)
        return false;
    if (group->faults > (group->count - 1) / 2)
        group->faults = (group->count - 1) / 2;
    if (group->faults > full - 1)
        group->faults = full - 1;
    return true;
}

/* A membership is only proposed if it tolerates the members of it that are
 * already unavailable. A member without recoverable state when the boundary
 * commits (crashed, or owing a quorum recovery, whether a member or a learner
 * until now) rejoins the new epoch only through quorum recovery there, which
 * needs q = n - f responses from that epoch's other members, and handoff
 * readiness needs q promises (protocol.md "Authority and quorums", "Epoch
 * handoff and witnesses"). With more such members than the new f, neither
 * quorum can ever form: the configuration is born beyond its fault tolerance,
 * an administrative error rather than a liveness bug. A late learner may never
 * promise either, so it counts too. crash_allowed bounds later crashes by the
 * proposed group as well, so this check closes the only gap. */
static bool group_tolerates_unavailable(const struct simulation *s,
                                        const struct group *group)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < group->count; ++i) {
        uint32_t index = (uint32_t)group->members[i].id - 1;
        if (unavailable(s, index) || late_learner(s, index))
            ++count;
    }
    return count <= group->faults;
}

static void send_reconfigure(struct simulation *s, uint32_t index)
{
    const struct vsr_membership membership = {
        s->proposed.epoch, s->proposed.members, s->proposed.count,
        s->proposed.faults};
    const struct vsr_request request = {{{ADMIN_CLIENT, 1}, s->admin_number},
                                        s->known.epoch,
                                        VSR_REQUEST_RECONFIGURE,
                                        0,
                                        &membership};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++s->route, &request,
                                    1};
    struct mem_step result;
    record(s, "reconfigure", index, s->proposed.epoch);
    result = mem_node_event(s->nodes[index], &event);
    CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
}

static void propose(struct simulation *s, uint32_t index)
{
    struct group group = s->known;
    uint32_t warm[MAX_NODES];
    uint32_t warm_count = 0;
    uint32_t kind = choose(s, 8);
    for (uint32_t i = 0; i < s->count; ++i)
        if (warmed(s, i))
            warm[warm_count++] = i;
    group.epoch = s->known.epoch + 1;
    if ((kind == 0 || kind == 1 || kind == 5) && warm_count == 0)
        kind = 4;
    switch (kind) {
    case 0:
    case 1: {
        /* Admit one warmed learner in its warm-up role. */
        uint32_t pick = warm[choose(s, warm_count)];
        if (group.count >= MAX_NODES)
            return;
        group_insert(&group, (struct vsr_member){pick + 1, s->role[pick], 0});
        if (choose(s, 2) == 0)
            group.faults = (group.count - 1) / 2;
        break;
    }
    case 2:
        if (group.count == 1)
            return;
        group_remove(&group, choose(s, group.count));
        break;
    case 3: {
        struct vsr_member *member = &group.members[choose(s, group.count)];
        member->role = member->role == VSR_MEMBER_FULL ? VSR_MEMBER_WITNESS
                                                       : VSR_MEMBER_FULL;
        break;
    }
    case 4:
        group.faults = choose(s, (group.count + 1) / 2);
        break;
    case 5:
        /* A fully disjoint successor group made of warmed learners. */
        group.count = 0;
        for (uint32_t i = 0; i < warm_count; ++i)
            group_insert(&group,
                         (struct vsr_member){warm[i] + 1, s->role[warm[i]], 0});
        group.faults = (group.count - 1) / 2;
        break;
    default:
        /* Same members, next epoch: a pure epoch bump. */
        break;
    }
    if (!group_valid(&group) || !group_tolerates_unavailable(s, &group))
        return;
    for (uint32_t i = 0; i < group.count; ++i) {
        uint32_t member = (uint32_t)group.members[i].id - 1;
        if (late_learner(s, member)) {
            s->behind[member] = s->known.epoch;
            record(s, "late_learner", member, state(s->nodes[member]).epoch);
        }
    }
    s->proposed = group;
    s->proposing = true;
    ++s->admin_number;
    send_reconfigure(s, index);
}

static void send_check_epoch(struct simulation *s, uint32_t index)
{
    const struct vsr_check_epoch check_epoch = {s->check_target};
    const struct vsr_request request = {{{CHECK_CLIENT, 1}, s->check_number},
                                        s->known.epoch,
                                        VSR_REQUEST_CHECK_EPOCH,
                                        0,
                                        &check_epoch};
    const struct vsr_event event = {VSR_EVENT_REQUEST, 0, ++s->route, &request,
                                    1};
    struct mem_step result;
    record(s, "check_epoch", index, s->check_target);
    result = mem_node_event(s->nodes[index], &event);
    CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
}

static void membership_step(struct simulation *s)
{
    uint32_t kind = choose(s, 8);
    uint32_t index = choose(s, s->count);
    if (kind < 2) {
        spawn_learner(s);
        return;
    }
    if (!alive(s, index))
        return;
    if (kind < 4) {
        /* A new fence, or the same one again through a redirect. */
        if (!s->checking) {
            CHECK(s->known.epoch < UINT32_MAX);
            s->check_target = choose(s, (uint32_t)s->known.epoch + 1);
            ++s->check_number;
            s->checking = true;
        }
        send_check_epoch(s, index);
        return;
    }
    if (s->proposing)
        send_reconfigure(s, index);
    else
        propose(s, index);
}

/* Either number replaces the last one, so a replica may also be told of less
 * than it had, with entries accepted on the strength of the old number. */
static void report_room(struct simulation *s, uint32_t index, uint32_t type,
                        uint64_t number)
{
    const struct vsr_event event = {type, 0, number, NULL, 0};
    record(s, type == VSR_EVENT_ROOM ? "room" : "client_room", index, number);
    for (unsigned attempt = 0; attempt < 10000; ++attempt) {
        struct mem_step result = mem_node_event(s->nodes[index], &event);
        CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
        if (result.consumed == 1)
            return;
    }
    CHECK(false);
}

/* The node of a small log says itself how many entries fit. */
static bool tells_room(const struct simulation *s, uint32_t index)
{
    return (s->bounded & (UINT32_C(1) << index)) != 0;
}

static void room_step(struct simulation *s)
{
    uint32_t index = choose(s, s->count);
    uint32_t type = choose(s, 2) == 0 ? VSR_EVENT_ROOM : VSR_EVENT_CLIENT_ROOM;
    uint32_t number = choose(s, 4);
    if (alive(s, index) && (s->limited & (UINT32_C(1) << index)) != 0 &&
        (type != VSR_EVENT_ROOM || !tells_room(s, index)))
        report_room(s, index, type, number);
}

static void random_event(struct simulation *s)
{
    if (flag(s, SCENARIO_MEMBERSHIP) && choose(s, 8) == 0) {
        membership_step(s);
        return;
    }
    if (flag(s, SCENARIO_ROOM) && choose(s, ROOM_ODDS) == 0) {
        room_step(s);
        return;
    }
    if (flag(s, SCENARIO_LATE_VOTES) && choose(s, LATE_ODDS) == 0) {
        late_votes_step(s);
        return;
    }
    uint32_t action = choose(s, 24);
    uint32_t index = choose(s, s->count);
    struct mem_node *node = s->nodes[index];
    if (action == 23) {
        if (flag(s, SCENARIO_READS))
            read_before(s, index);
        if (flag(s, SCENARIO_HARSH)) {
            harsh(s, index);
            return;
        }
        if (s->crashed >= 0) {
            if (!flag(s, SCENARIO_LATE_VOTES) ||
                restartable(s, (uint32_t)s->crashed))
                restart(s, (uint32_t)s->crashed);
        } else {
            /* In replicated mode an un-recovered restart still counts as a
             * failed member. Sequential crashes must not remove the recovery
             * quorum merely because all processes have been restarted. */
            for (uint32_t i = 0; i < s->count; ++i)
                if (!alive(s, i) ||
                    state(s->nodes[i]).state != VSR_STATE_NORMAL)
                    return;
            /* A group without fault tolerance has no member to spare, nor does
             * a proposal of one. Without late votes such crashes remain, or
             * other seeds' schedules would change. */
            if (flag(s, SCENARIO_LATE_VOTES) && !crash_allowed(s, index))
                return;
            crash(s, index, 2);
            s->crashed = (int)index;
        }
        return;
    }
    if (action >= 12 && action < 17) {
        size_t count = mem_cluster_messages(s->cluster);
        size_t message;
        if (!choose_message(s, &message))
            return;
        if (action == 15) {
            record(s, "drop", message, 0);
            mem_cluster_drop(s->cluster, message);
        } else if (action == 16 && count < 256) {
            record(s, "duplicate", message, 0);
            mem_cluster_duplicate(s->cluster, message);
        } else {
            record(s, "deliver", message, 0);
            uint64_t to;
            const struct vsr_message *wire =
                mem_cluster_message(s->cluster, message, &to);
            CHECK(wire->from >= 1 && wire->from <= s->count && to >= 1 &&
                  to <= s->count);
            if (partitioned(s, wire->from, to))
                mem_cluster_drop(s->cluster, message);
            else
                (void)mem_cluster_deliver(s->cluster, message);
        }
        return;
    }
    if (!mem_node_alive(node))
        return;
    if (action < 12) {
        size_t count = mem_node_effects(node);
        if (count != 0) {
            CHECK(count <= UINT32_MAX);
            size_t effect = choose(s, (uint32_t)count);
            const struct vsr_op *op = mem_node_effect(node, effect);
            bool dead = send_to_dead(s, op);
            /* Every SEND draws, so that a schedule's choices do not depend on
             * which members are down. */
            bool fail = op->type == VSR_OP_SEND && choose(s, 32) == 0;
            int result = fail || dead ? VSR_IO_RETRY : VSR_IO_OK;
            if (flag(s, SCENARIO_IO_FAULTS) && !s->healing &&
                s->faults_left != 0 && retryable(op->type) &&
                choose(s, 8) == 0) {
                /* Absence would be unexpected from a LOAD and fences a
                 * SNAPSHOT_SYNC; the others may retry or rediscover after
                 * both transient statuses. */
                result = op->type != VSR_OP_LOAD &&
                                 op->type != VSR_OP_SNAPSHOT_SYNC &&
                                 choose(s, 2) == 0
                             ? VSR_IO_NOT_FOUND
                             : VSR_IO_RETRY;
                --s->faults_left;
                record(s, "fault", op->id, (uint64_t)result);
            }
            record(s, action < 3 ? "execute" : "complete", index, op->id);
            if (action < 3)
                (void)mem_node_execute(node, effect, result);
            else if (dead) {
                /* Its message may have left while the peer was up; the status
                 * recorded then must not hide that the peer is down now. */
                struct mem_step step =
                    mem_node_notify(node, effect, result, NULL);
                CHECK(step.result == VSR_OK || step.result == VSR_AGAIN);
            } else
                (void)mem_node_complete(node, effect, result);
        } else {
            record(s, "drain", index, 0);
            (void)mem_node_event(node, NULL);
        }
    } else if (action == 17 || action == 18) {
        submit(s, index, choose(s, CLIENTS));
    } else if (action == 19) {
        if (flag(s, SCENARIO_READS))
            read_before(s, index);
        s->now += choose(s, 8);
        record(s, "time", index, s->now);
        tick(s, index);
    } else if (action == 20) {
        const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
        record(s, "checkpoint", index, 0);
        (void)mem_node_event(node, &hint);
    } else if (action == 21) {
        issue_read(s, index, choose(s, 2), state(node).committed);
    } else {
        if (flag(s, SCENARIO_PARTITION)) {
            if (flag(s, SCENARIO_READS))
                read_before(s, index);
            s->partition = s->partition == 0
                               ? 1 + choose(s, (UINT32_C(1) << s->count) - 2)
                               : 0;
            record(s, "partition", s->partition, 0);
        }
        record(s, "drain", index, 0);
        (void)mem_node_event(node, NULL);
    }
}

/* Liveness after faults cease. */

/* Whether some member of a group but the replica itself still answers. A RETIRED
 * one doesn't. */
static bool answers(const struct simulation *s,
                    const struct vsr_membership *membership, uint32_t index)
{
    for (uint32_t i = 0; i < membership->count; ++i) {
        const uint32_t peer = (uint32_t)(membership->members[i].id - 1);
        CHECK(peer < s->count);
        if (peer != index && alive(s, peer) &&
            state(s->nodes[peer]).state != VSR_STATE_RETIRED)
            return true;
    }
    return false;
}

/* Every member that a running replica would take a later epoch from, those of its
 * configuration and of its seed, has retired or stopped. It can't find the group
 * by itself, so the host starts it again (vsr-api.md "Initialization"). */
static bool cut_off(const struct simulation *s, uint32_t index)
{
    const struct vsr_status current = state(s->nodes[index]);
    const struct vsr_membership seed = membership_of(&s->hint[index]);
    return current.epoch < s->known.epoch &&
           !answers(s, current.configuration->current, index) &&
           !answers(s, &seed, index);
}

/* Whether nothing is left for this replica to do once the new request has
 * committed. */
static bool done(const struct simulation *s, uint32_t index, uint64_t target)
{
    const struct vsr_member *member = group_member(&s->known, index + 1);
    struct vsr_status current;
    if (!alive(s, index))
        return removed(s, index);
    current = state(s->nodes[index]);
    if (current.state == VSR_STATE_RETIRED)
        return member == NULL && removed(s, index);
    /* A removed member retires. One that was admitted and removed while it was
     * away can't know that, and goes on as a learner. A learner follows the group
     * into the current epoch and keeps up with what it commits. */
    if (current.state !=
        (member != NULL ? VSR_STATE_NORMAL : VSR_STATE_WARMING))
        return false;
    if (member == NULL && s->named[index])
        return false;
    if (current.epoch != s->known.epoch ||
        current.configuration->phase != VSR_EPOCH_STEADY ||
        current.committed < target)
        return false;
    return member == NULL || member->role != VSR_MEMBER_FULL ||
           current.applied >= target;
}

static bool converged(const struct simulation *s, uint64_t target)
{
    for (uint32_t i = 0; i < s->count; ++i)
        if (!done(s, i, target))
            return false;
    return true;
}

static void heal(struct simulation *s)
{
    uint64_t committed = 0;
    s->healing = true;
    s->partition = 0;
    for (uint32_t i = 0; i < s->count; ++i)
        if (!alive(s, i) && restartable(s, i))
            restart(s, i);
    if (flag(s, SCENARIO_ROOM))
        for (uint32_t i = 0; i < s->count; ++i)
            if (alive(s, i)) {
                if (!tells_room(s, i))
                    report_room(s, i, VSR_EVENT_ROOM, 1u << 20);
                report_room(s, i, VSR_EVENT_CLIENT_ROOM, 1u << 20);
            }
    /* A stable network, available members, and fair effect completions must
     * eventually admit and execute a new request on every full replica of the
     * current membership; removed members retire and learners warm up to that
     * request in the current epoch. */
    for (unsigned round = 0; round < 1000; ++round) {
        s->now += 5;
        record(s, "heal", round, s->now);
        for (uint32_t i = 0; i < s->count; ++i)
            if (alive(s, i))
                tick(s, i);
        CHECK(mem_cluster_run(s->cluster, 100000) < 100000);
        observe(s);
        for (uint32_t i = 0; i < s->count; ++i) {
            if (!alive(s, i) || s->reseeded[i] || done(s, i, committed) ||
                !cut_off(s, i))
                continue;
            /* It stops in good order, so a replicated store survives too. */
            s->reseeded[i] = true;
            mem_node_flush(s->nodes[i]);
            take_down(s, i, false);
            restart(s, i);
        }
        for (uint32_t i = 0; i < s->count; ++i) {
            struct vsr_status current;
            if (!alive(s, i))
                continue;
            current = state(s->nodes[i]);
            if (committed == 0 && current.state == VSR_STATE_NORMAL &&
                current.primary == i + 1 && current.epoch == s->known.epoch &&
                group_member(&s->known, i + 1) != NULL) {
                const struct vsr_blob body = {0};
                const struct vsr_request request = {{{HEAL_CLIENT, 1}, 1},
                                                    s->known.epoch,
                                                    VSR_REQUEST_COMMAND,
                                                    0,
                                                    &body};
                const struct vsr_event input = {VSR_EVENT_REQUEST, 0,
                                                ++s->route, &request, 1};
                struct mem_step result = mem_node_event(s->nodes[i], &input);
                CHECK(result.result == VSR_OK || result.result == VSR_AGAIN);
            }
            for (size_t j = 0; j < mem_node_replies(s->nodes[i]); ++j) {
                const struct vsr_reply *reply =
                    mem_node_reply(s->nodes[i], j, NULL);
                if (reply->request.client.hi == HEAL_CLIENT &&
                    reply->status == VSR_REPLY_OK)
                    committed = reply->op;
            }
        }
        check(s);
        if (committed != 0 && converged(s, committed))
            return;
    }
    for (uint32_t i = 0; i < s->count; ++i) {
        struct vsr_status current;
        if (!alive(s, i)) {
            fprintf(stderr, "node %u stopped\n", i + 1);
            continue;
        }
        current = state(s->nodes[i]);
        fprintf(stderr,
                "node %u state=%u epoch=%" PRIu64 " view=%" PRIu64
                " commit=%" PRIu64 " apply=%" PRIu64 " role=%u phase=%u\n",
                i + 1, current.state, current.epoch, current.view,
                current.committed, current.applied, current.role,
                current.configuration == NULL ? 0
                                              : current.configuration->phase);
    }
    fprintf(stderr,
            "membership epoch=%" PRIu64 " count=%u faults=%u target=%" PRIu64
            "\n",
            s->known.epoch, s->known.count, s->known.faults, committed);
    for (uint32_t i = 0; i < s->known.count; ++i)
        fprintf(stderr, "member %" PRIu64 " role=%u\n", s->known.members[i].id,
                s->known.members[i].role);
    CHECK(false);
}

static void warm_up(struct simulation *s)
{
    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t client = i % CLIENTS;
        uint64_t number_before = s->requests[client];
        for (unsigned attempt = 0;
             attempt < 1000 && s->requests[client] == number_before;
             ++attempt) {
            submit(s, 0, client);
            CHECK(mem_cluster_run(s->cluster, 100000) < 100000);
            check(s);
        }
        CHECK(s->requests[client] > number_before);
    }
    s->now = 10;
    for (uint32_t i = 0; i < s->count; ++i)
        tick(s, i);
    CHECK(mem_cluster_run(s->cluster, 100000) < 100000);
    if ((s->seed & 1u) != 0) {
        for (uint32_t i = 0; i < s->count; ++i) {
            const struct vsr_event hint = {VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0};
            (void)mem_node_event(s->nodes[i], &hint);
        }
        CHECK(mem_cluster_run(s->cluster, 100000) < 100000);
    }
    check(s);
}

void scenario_run(const struct scenario_options *options,
                  const struct scenario_source *source)
{
    struct simulation s = {.cluster = mem_cluster_create(),
                           .source = source,
                           .seed = options->seed,
                           .crashed = -1,
                           .profile = options->profile,
                           .trace = options->trace};
    CHECK(options->profile <= SCENARIO_PROFILE_MAX);
    s.count = 3 + choose(&s, 3);
    uint32_t faults = s.count == 5 ? 2 : 1;
    bool witness = choose(&s, 2) != 0;
    s.durability = choose(&s, 2);
    uint32_t operations = UINT32_C(1) << choose(&s, 5);
    uint32_t cache = UINT32_C(1) << choose(&s, 4);
    s.faults_left = options->steps / 4;
    s.known.epoch = 0;
    s.known.count = s.count;
    s.known.faults = faults;
    for (uint32_t i = 0; i < s.count; ++i) {
        s.known.members[i] = (struct vsr_member){
            i + 1,
            witness && i + 1 == s.count ? VSR_MEMBER_WITNESS : VSR_MEMBER_FULL,
            0};
        s.role[i] = s.known.members[i].role;
        s.was_member[i] = true;
    }
    const struct vsr_membership initial = {0, s.known.members, s.count, faults};
    remember_epoch(&s, &initial);
    snprintf(header, sizeof(header),
             "seed=%" PRIu64 " steps=%u nodes=%u f=%u witness=%u durability=%u "
             "operations=%u cache=%u profile=%u",
             options->seed, options->steps, s.count, faults, (unsigned)witness,
             s.durability, operations, cache, options->profile);
    if (!options->quiet)
        fprintf(stderr, "%s\n", header);
    s.base = mem_options(1, NULL);
    s.base.durability = s.durability;
    s.base.limits.operations = operations;
    s.base.limits.log_cache_entries = cache;
    s.base.limits.batch_entries = cache;
    if (flag(&s, SCENARIO_MINIMAL)) {
        s.base.limits.transfers = 1;
        s.base.limits.input_leases = 9;
        s.base.limits.command_bytes = 32;
        s.base.limits.result_bytes = 18;
        s.base.limits.manifest_bytes = 8;
        s.base.limits.message_bytes = 40;
        s.base.limits.pinned_payload_bytes = 154;
    }
    for (uint32_t i = 0; i < s.count; ++i) {
        struct vsr_options node_options = s.base;
        node_options.replica = i + 1;
        node_options.incarnation = (struct vsr_id){i + 1, 1};
        node_options.seed = &initial;
        node_options.limits.client_cache_entries = 1 + choose(&s, 4);
        node_options.limits.work_per_step = 1 + choose(&s, 16);
        s.nodes[i] = mem_cluster_add(s.cluster, &node_options);
        s.incarnation[i] = 1;
        s.hint[i] = s.known;
        mem_node_output_capacity(s.nodes[i], 1 + choose(&s, 4));
        time_event(s.nodes[i], 0);
    }
    if (flag(&s, SCENARIO_ROOM))
        s.limited = choose(&s, UINT32_C(1) << s.count);
    if (flag(&s, SCENARIO_SMALL_LOG)) {
        s.bounded = choose(&s, UINT32_C(1) << s.count);
        for (uint32_t i = 0; i < s.count; ++i)
            if (tells_room(&s, i))
                mem_node_bound_log(s.nodes[i], SMALL_LOG);
    }
    for (uint32_t i = 0; i < CLIENTS; ++i)
        s.requests[i] = 1;
    CHECK(mem_cluster_run(s.cluster, 100000) < 100000);
    if (flag(&s, SCENARIO_WARM))
        warm_up(&s);
    for (s.step = 0; s.step < options->steps; ++s.step) {
        random_event(&s);
        check(&s);
    }
    heal(&s);
    mem_cluster_destroy(s.cluster);
}
