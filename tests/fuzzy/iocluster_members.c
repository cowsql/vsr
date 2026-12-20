#include "config.h"

#include "fuzzy/iocluster.h"

#include "lib/check.h"
#include "vsr-io.h"
#include "vsr-sim.h"
#include "vsr.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/*
 * Flag 32 of the seeded I/O scheduler, membership changes
 * (docs/design/iocluster-members.md): learners start on nodes that hold no
 * replica, RECONFIGUREs admit them, remove members and replace them, a member
 * dies and is replaced, and the nodes of replicas that are gone are cleared for
 * the next one. One client, the administrator, has one RECONFIGURE open at a
 * time and sends it, the same number and body, until it is answered.
 *
 * iocluster.c holds what every family shares of it: the configurations in
 * force, the failure budget over them, and I11.
 */

#define MEMBERS_MIN 3u       /* Of every group proposed; IOW_MEMBERS at most. */
#define MEMBERS_LEARNERS 2u  /* At once. */
#define MEMBERS_WAIT_MAX 32u /* The longest wait, in view timeouts. */

#define JOIN_WEIGHT 2u
#define PROPOSE_WEIGHT 2u
#define KILL_WEIGHT 1u
#define CLEAR_WEIGHT 1u

enum change_kind { CHANGE_REPLACE, CHANGE_ADD, CHANGE_REMOVE, CHANGES };

static const uint32_t change_weights[CHANGES] = {3, 2, 2};
/* Of one kind: a member to take out, a learner to put in. */
#define CHANGES_MAX (IOW_MEMBERS * MEMBERS_LEARNERS)

/* The replicas each node has held. */
static uint32_t generations[IOW_NODES];

/* The administrator, and its request. */
static struct {
    uint64_t number; /* 0 before the first. */
    struct ioc_configuration body;
    bool open;  /* Not answered yet. */
    bool asked; /* Sent and waiting at `member`, on `route`. */
    uint32_t member;
    uint32_t incarnation; /* Of the member's node. */
    uint64_t route;
    uint64_t sent_ns;
    uint64_t wait_ns; /* Sent again after this without a reply, and doubled
                         then. */
    uint64_t next_ns; /* After a refusal: it sends no sooner. */
    uint64_t hint;    /* The primary a refusal named; 0: none. */
} admin;

/* -------------------------------------------------------------------------
 * Replicas
 * ---------------------------------------------------------------------- */

static bool learner(uint32_t index)
{
    const struct ioc_member *m = &ioc.member[index];

    return m->replica != VSR_NO_REPLICA && !m->named;
}

/* A learner that a proposal may name: it follows the latest known group. One that
 * is behind would count as unavailable
 * (docs/design/decisions/late-learner-counts-as-unavailable.md). */
static bool ready(uint32_t index)
{
    struct vsr_status core;

    if (!learner(index) || !ioc_up(index)) {
        return false;
    }
    vsr_io_replica_status(ioc.member[index].app->replica, &core, NULL);
    return core.failure.code == VSR_FAILURE_NONE &&
           core.state == VSR_STATE_WARMING &&
           core.configuration->current->epoch == ioc.known.epoch &&
           core.configuration->phase == VSR_EPOCH_STEADY;
}

/* The nodes a learner may start on. */
static uint32_t free_nodes(uint32_t *out)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc.member[i].replica == VSR_NO_REPLICA &&
            generations[i] < IOC_GENERATIONS && !ioc_disk_faulted(i)) {
            out[count++] = i;
        }
    }
    return count;
}

static uint32_t learners(void)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        count += learner(i) ? 1u : 0u;
    }
    return count;
}

/* A replica that is dead and that a configuration in force names. */
static bool dead_member(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc.member[i].dead && ioc_in_force(ioc.member[i].replica)) {
            return true;
        }
    }
    return false;
}

static void join(uint32_t index)
{
    struct ioc_member *m = &ioc.member[index];
    struct iow_app *app = m->app;
    const struct vsr_membership seed = ioc_membership(&ioc.known);

    m->replica = index + 1 + (uint64_t)ioc.nodes * generations[index]++;
    iow_replica_options(app, iow_cluster(1), m->replica, ioc.members,
                        VSR_START_JOIN, 0);
    iow_replica_seed(app, &seed);
    CHECK(iow_attach_with(app->node, 0) == app);
    app->fetch_by_stream = ioc_draw(2) == 1;
    iow_sync_root(app->node);
    ioc.changes.joined++;
    ioc_trace("members: learner %" PRIu64
              " joins on member %u in epoch %" PRIu64 " (fetch by stream %d)",
              m->replica, index + 1, ioc.known.epoch, app->fetch_by_stream);
}

/* The members that may die now: the budget holds without them for good. */
static uint32_t mortal(uint32_t *out)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc_up(i) && ioc_names(&ioc.known, ioc.member[i].replica) &&
            ioc_may_owe(1u << i)) {
            out[count++] = i;
        }
    }
    return count;
}

static void kill(uint32_t index)
{
    ioc_trace("members: member %u dies", index + 1);
    ioc_crash(index);
    ioc.member[index].dead = true;
    ioc.changes.died++;
}

/* The nodes to clear: of a removed replica, or of a learner that isn't
 * ready. */
static uint32_t clearable(uint32_t *out)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const struct ioc_member *m = &ioc.member[i];

        if (m->replica != VSR_NO_REPLICA && !ioc_in_force(m->replica) &&
            (m->named || !ready(i))) {
            out[count++] = i;
        }
    }
    return count;
}

/* -------------------------------------------------------------------------
 * Proposals
 * ---------------------------------------------------------------------- */

/* The membership after `known` without the replica `out` and with `in`, each
 * VSR_NO_REPLICA for none. */
static struct ioc_configuration successor(uint64_t out, uint64_t in)
{
    struct ioc_configuration next = {0};

    next.epoch = ioc.known.epoch + 1;
    for (uint32_t i = 0; i < ioc.known.count; ++i) {
        if (ioc.known.members[i].id != out) {
            next.members[next.count++] = ioc.known.members[i];
        }
    }
    if (in != VSR_NO_REPLICA) {
        uint32_t at = next.count++;

        CHECK(next.count <= IOW_MEMBERS);
        for (; at > 0 && next.members[at - 1].id > in; --at) {
            next.members[at] = next.members[at - 1];
        }
        next.members[at].id = in;
        next.members[at].role = VSR_MEMBER_FULL;
    }
    next.f = (next.count - 1) / 2;
    return next;
}

/* Whether at most f members of `c` are down or owe a recovery. A ready
 * learner can still owe one; count each unavailable replica only once
 * (docs/protocol.md "Epoch handoff and witnesses"). */
static bool tolerates(const struct ioc_configuration *c)
{
    uint32_t lacking = 0;

    for (uint32_t i = 0; i < c->count; ++i) {
        const uint32_t index = ioc_index(c->members[i].id);
        const struct ioc_member *m = &ioc.member[index];

        if (m->down || m->owes || ioc_records_debt(index)) {
            lacking++;
        }
    }
    return lacking <= c->f;
}

/* The memberships of one kind that may be proposed now, in `out`, CHANGES_MAX
 * at most. The member taken out is the dead one if there is one. */
static uint32_t changes(uint32_t kind, struct ioc_configuration *out)
{
    uint64_t leaving[IOW_MEMBERS] = {VSR_NO_REPLICA};
    uint64_t coming[MEMBERS_LEARNERS] = {VSR_NO_REPLICA};
    uint32_t leaving_count = kind == CHANGE_ADD ? 1 : 0;
    uint32_t coming_count = kind == CHANGE_REMOVE ? 1 : 0;
    uint32_t count = 0;

    if ((kind == CHANGE_ADD && ioc.known.count == IOW_MEMBERS) ||
        (kind == CHANGE_REMOVE && ioc.known.count == MEMBERS_MIN)) {
        return 0;
    }
    for (uint32_t i = 0; kind != CHANGE_ADD && i < ioc.known.count; ++i) {
        const uint64_t id = ioc.known.members[i].id;

        if (ioc.member[ioc_index(id)].dead) {
            leaving[0] = id;
            leaving_count = 1;
            break;
        }
        leaving[leaving_count++] = id;
    }
    for (uint32_t i = 0; kind != CHANGE_REMOVE && i < ioc.nodes; ++i) {
        if (ready(i)) {
            coming[coming_count++] = ioc.member[i].replica;
        }
    }
    for (uint32_t i = 0; i < leaving_count; ++i) {
        for (uint32_t j = 0; j < coming_count; ++j) {
            out[count] = successor(leaving[i], coming[j]);
            count += tolerates(&out[count]) ? 1u : 0u;
        }
    }
    return count;
}

/* What may be proposed now, by kind; returns the sum of the kinds' weights. */
struct proposals {
    struct ioc_configuration of[CHANGES][CHANGES_MAX];
    uint32_t count[CHANGES];
};

static uint32_t proposals(struct proposals *p)
{
    uint32_t total = 0;

    memset(p, 0, sizeof(*p));
    if (admin.open || ioc.proposed.count > 0) {
        return 0;
    }
    for (uint32_t kind = 0; kind < CHANGES; ++kind) {
        p->count[kind] = changes(kind, p->of[kind]);
        total += p->count[kind] > 0 ? change_weights[kind] : 0;
    }
    return total;
}

/* -------------------------------------------------------------------------
 * The administrator
 * ---------------------------------------------------------------------- */

/* The primary a reply named, or a drawn replica, up and of the latest known
 * group or of the one proposed. */
static bool target(uint32_t *member)
{
    uint32_t up[IOW_NODES];
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const uint64_t id = ioc.member[i].replica;

        if (!ioc_up(i) ||
            (!ioc_names(&ioc.known, id) && !ioc_names(&ioc.proposed, id))) {
            continue;
        }
        if (id == admin.hint) {
            *member = i;
            return true;
        }
        up[count++] = i;
    }
    if (count == 0) {
        return false;
    }
    *member = up[ioc_draw(count)];
    return true;
}

/* Sends the open request when it is due. While the proposal may not be
 * committed, not to a group that lacks too many members: if no send reached the
 * log so far, this one proposes it. */
static void admin_drive(void)
{
    const uint64_t most = MEMBERS_WAIT_MAX * ioc.sizes.view_timeout_ns;
    const uint64_t now = iow_now();
    struct vsr_membership body;
    uint32_t member;

    if (admin.asked && (!ioc_up(admin.member) ||
                        ioc.member[admin.member].app->node->incarnation !=
                            admin.incarnation)) {
        admin.asked = false; /* The member it waited on crashed. */
    }
    if (!admin.open || now < admin.next_ns ||
        (admin.asked && now - admin.sent_ns < admin.wait_ns) ||
        (ioc.proposed.count > 0 && !tolerates(&ioc.proposed)) ||
        !target(&member)) {
        return;
    }
    if (admin.asked) {
        admin.wait_ns = 2 * admin.wait_ns < most ? 2 * admin.wait_ns : most;
    }
    body = ioc_membership(&admin.body);
    admin.route = iow_reconfigure_to(ioc.member[member].app, IOC_ADMIN,
                                     admin.number, &body);
    admin.member = member;
    admin.incarnation = ioc.member[member].app->node->incarnation;
    admin.asked = true;
    admin.sent_ns = now;
    admin.hint = VSR_NO_REPLICA;
    ioc_trace("members: reconfigure %" PRIu64 " to epoch %" PRIu64
              " sent to member %u",
              admin.number, body.epoch, member + 1);
}

static void propose(void)
{
    static const char *const names[CHANGES] = {"replace", "add", "remove"};
    static struct proposals p;
    uint32_t pick = ioc_draw(proposals(&p));
    uint32_t kind = 0;
    const struct ioc_configuration *next;
    char ids[64];
    size_t used = 0;

    for (; p.count[kind] == 0 || pick >= change_weights[kind]; ++kind) {
        pick -= p.count[kind] > 0 ? change_weights[kind] : 0;
    }
    next = &p.of[kind][ioc_draw(p.count[kind])];
    ioc.changes.replaced += kind == CHANGE_REPLACE ? 1u : 0u;
    ioc.changes.added += kind == CHANGE_ADD ? 1u : 0u;
    ioc.changes.removed += kind == CHANGE_REMOVE ? 1u : 0u;
    ioc_propose(next);
    admin.number++;
    admin.body = *next;
    admin.open = true;
    admin.asked = false;
    admin.next_ns = 0;
    admin.hint = VSR_NO_REPLICA;
    admin.wait_ns = (1 + ioc_draw(4)) * ioc.sizes.view_timeout_ns;
    for (uint32_t i = 0; i < next->count; ++i) {
        used += (size_t)snprintf(ids + used, sizeof(ids) - used, " %" PRIu64,
                                 next->members[i].id);
        CHECK(used < sizeof(ids));
    }
    ioc_trace("members: %s, epoch %" PRIu64 " of%s with f %u", names[kind],
              next->epoch, ids, next->f);
    admin_drive();
}

static bool members_reply(struct iow_app *app, uint64_t route,
                          const struct vsr_reply *reply)
{
    const struct vsr_id client = iow_client(IOC_ADMIN);
    const uint64_t number = reply->request.number;

    if (reply->request.client.hi != client.hi ||
        reply->request.client.lo != client.lo) {
        return false;
    }
    switch (reply->status) {
    case VSR_REPLY_OK:
        CHECK((reply->flags & VSR_REPLY_EXECUTED) != 0);
        if (admin.open && number == admin.number) {
            if (ioc.proposed.count > 0) {
                ioc_commit();
            }
            admin.open = false;
            admin.asked = false;
            ioc_trace("members: reconfigure %" PRIu64
                      " answered at op %" PRIu64,
                      number, reply->op);
        }
        return true;
    case VSR_REPLY_NOT_PRIMARY:
    case VSR_REPLY_BUSY:
    case VSR_REPLY_NEW_EPOCH:
        if (admin.asked && ioc.member[admin.member].app == app &&
            admin.route == route) {
            admin.asked = false;
            admin.hint = reply->primary;
            admin.next_ns = iow_now() + ioc.sizes.retry_ns;
        }
        return true;
    case VSR_REPLY_STALE_REQUEST:
        if (number < admin.number) {
            return true;
        }
        break;
    default:
        break;
    }
    fprintf(stderr,
            "administrator request %" PRIu64
            ": reply status %u, which vsr-api.md rules out\n",
            number, reply->status);
    CHECK(false);
    return true;
}

/* -------------------------------------------------------------------------
 * The family
 * ---------------------------------------------------------------------- */

static void members_configure(void)
{
    memset(&admin, 0, sizeof(admin));
    for (uint32_t i = 0; i < IOW_NODES; ++i) {
        generations[i] = i < ioc.members ? 1 : 0;
    }
    ioc_header("  membership: nodes %u, %u replicas each at most", ioc.nodes,
               IOC_GENERATIONS);
}

/* Every id on its node: start authorizes those of the first group. */
static void members_open(void)
{
    for (uint32_t id = ioc.members + 1; id <= ioc.nodes * IOC_GENERATIONS;
         ++id) {
        iow_authorize(iow_cluster(1), id, ioc_index(id) + 1);
    }
}

enum action { ACTION_JOIN, ACTION_PROPOSE, ACTION_KILL, ACTION_CLEAR, ACTIONS };

static uint32_t members_weights(uint32_t *weights)
{
    static struct proposals p;
    uint32_t nodes[IOW_NODES];
    const bool room = free_nodes(nodes) > 0;
    const uint32_t warming = learners();

    memset(weights, 0, ACTIONS * sizeof(weights[0]));
    if (ioc.ending) {
        return 0;
    }
    weights[ACTION_JOIN] = room && warming < MEMBERS_LEARNERS ? JOIN_WEIGHT : 0;
    weights[ACTION_PROPOSE] = proposals(&p) > 0 ? PROPOSE_WEIGHT : 0;
    weights[ACTION_KILL] =
        !dead_member() && (room || warming > 0) && mortal(nodes) > 0
            ? KILL_WEIGHT
            : 0;
    weights[ACTION_CLEAR] = clearable(nodes) > 0 ? CLEAR_WEIGHT : 0;
    return weights[ACTION_JOIN] + weights[ACTION_PROPOSE] +
           weights[ACTION_KILL] + weights[ACTION_CLEAR];
}

static uint32_t members_weight(void)
{
    uint32_t weights[ACTIONS];

    return members_weights(weights);
}

static void members_act(void)
{
    uint32_t weights[ACTIONS];
    uint32_t nodes[IOW_NODES];
    uint32_t pick = ioc_draw(members_weights(weights));

    CHECK(!ioc.ending);
    if (pick < weights[ACTION_JOIN]) {
        join(nodes[ioc_draw(free_nodes(nodes))]);
    } else if ((pick -= weights[ACTION_JOIN]) < weights[ACTION_PROPOSE]) {
        propose();
    } else if ((pick -= weights[ACTION_PROPOSE]) < weights[ACTION_KILL]) {
        kill(nodes[ioc_draw(mortal(nodes))]);
    } else {
        ioc_clear(nodes[ioc_draw(clearable(nodes))]);
        ioc.changes.cleared++;
    }
}

/* A dead member that the group still needs may come back: its disk is as the
 * crash left it. */
static void members_stop(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        struct ioc_member *m = &ioc.member[i];

        if (m->dead && ioc_in_force(m->replica)) {
            m->dead = false;
            ioc_trace("members: dead member %u may start again", i + 1);
        }
    }
}

static bool members_settled(void)
{
    return !admin.open && ioc.proposed.count == 0;
}

static void dump_configuration(const char *name,
                               const struct ioc_configuration *c)
{
    fprintf(stderr, "%s: epoch %" PRIu64 " f %u members", name, c->epoch, c->f);
    for (uint32_t i = 0; i < c->count; ++i) {
        fprintf(stderr, " %" PRIu64, c->members[i].id);
    }
    fputc('\n', stderr);
}

static void members_dump(void)
{
    dump_configuration("known", &ioc.known);
    dump_configuration("proposed", &ioc.proposed);
    dump_configuration("previous", &ioc.previous);
    fprintf(stderr,
            "administrator: request %" PRIu64 " open %d asked %d member %u\n",
            admin.number, admin.open, admin.asked, admin.member + 1);
}

const struct ioc_family ioc_members = {.name = "members",
                                       .flag = IOC_MEMBERSHIP,
                                       .configure = members_configure,
                                       .weight = members_weight,
                                       .act = members_act,
                                       .stop = members_stop,
                                       .open = members_open,
                                       .drive = admin_drive,
                                       .reply = members_reply,
                                       .settled = members_settled,
                                       .dump = members_dump};

/* -------------------------------------------------------------------------
 * The examples
 * ---------------------------------------------------------------------- */

/* A group of `count`, replicas 1 to count on the first nodes, and learner
 * `count` + 1 on the next. */
static void example_group(uint32_t count)
{
    static struct iow_app none; /* Attached to nothing. */

    memset(&ioc, 0, sizeof(ioc));
    ioc.nodes = IOC_NODES;
    ioc.durability = VSR_REPLICATED;
    ioc.known.count = count;
    ioc.known.f = (count - 1) / 2;
    for (uint32_t i = 0; i <= count; ++i) {
        ioc.member[i].app = &none;
        ioc.member[i].replica = i + 1;
        ioc.member[i].named = i < count;
        if (i < count) {
            ioc.known.members[i].id = i + 1;
            ioc.known.members[i].role = VSR_MEMBER_FULL;
        }
    }
}

void ioc_members_examples(void)
{
    static struct ioc_configuration out[CHANGES_MAX];
    struct ioc_configuration next;

    /* Of {1, 2, 3}, 3 is dead, and 4 takes its place. While both groups are in
     * force neither 1 nor 2 may owe a recovery too: the old group would lack
     * two. 4 may, since the old one doesn't name it. */
    example_group(3);
    ioc.member[2].down = ioc.member[2].dead = true;
    next = successor(3, 4);
    CHECK(next.epoch == 1 && next.count == 3 && next.f == 1 &&
          next.members[0].id == 1 && next.members[1].id == 2 &&
          next.members[2].id == 4);
    CHECK(tolerates(&next));
    ioc_propose(&next);
    CHECK(ioc_may_owe(0) && !ioc_may_owe(1u << 0) && !ioc_may_owe(1u << 1) &&
          ioc_may_owe(1u << 3));
    /* A group that lacks more than its f members isn't proposed. */
    ioc.member[0].down = true;
    CHECK(tolerates(&next));
    ioc.member[1].down = true;
    CHECK(!tolerates(&next));

    /* Once it is committed, the old group stays in force until the handoff is
     * done: until then neither 1 nor 2 may owe a recovery, and then one may. 3
     * is gone for good. */
    ioc_commit();
    CHECK(ioc.known.epoch == 1 && ioc.proposed.count == 0);
    CHECK(ioc_may_owe(1u << 3) && !ioc_may_owe(1u << 0));
    memset(&ioc.previous, 0, sizeof(ioc.previous));
    CHECK(ioc_may_owe(1u << 0) && ioc_may_owe(1u << 2) &&
          !ioc_may_owe(1u << 0 | 1u << 3) && ioc_gone(2));

    /* An owing learner can replace dead 3, but then both 1 and 2 have to be
     * available. An identity that is both down and owing counts only once. */
    example_group(3);
    ioc.member[3].owes = true;
    next = successor(3, 4);
    ioc.member[2].down = ioc.member[2].dead = true;
    CHECK(tolerates(&next));
    ioc.member[1].down = true;
    CHECK(!tolerates(&next));
    ioc.member[1].down = false;
    ioc.member[3].down = true;
    CHECK(tolerates(&next));

    /* With 3 alive and 4 owing, the old group can spare 1 or 2, but the new
     * one, once proposed, can't. */
    ioc.member[2].down = ioc.member[2].dead = false;
    ioc.member[3].down = false;
    CHECK(ioc_may_owe(1u << 0) && !ioc_gone(3));
    ioc_propose(&next);
    CHECK(!ioc_may_owe(1u << 0) && !ioc_may_owe(1u << 1) &&
          ioc_may_owe(1u << 2));

    /* Of {1, 2, 3, 4}, all alive, any may go, and three stay. */
    example_group(4);
    CHECK(changes(CHANGE_REMOVE, out) == 4);
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(out[i].count == 3 && out[i].f == 1 && out[i].epoch == 1 &&
              !ioc_names(&out[i], i + 1));
    }
    /* With 2 dead, only 2. */
    ioc.member[1].down = ioc.member[1].dead = true;
    CHECK(changes(CHANGE_REMOVE, out) == 1 && !ioc_names(&out[0], 2));
    /* Three is the least. */
    example_group(3);
    CHECK(changes(CHANGE_REMOVE, out) == 0);
    memset(&ioc, 0, sizeof(ioc));
}
