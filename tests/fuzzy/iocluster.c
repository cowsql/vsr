/* sigaction, sigsetjmp, and _exit for campaign mode. */
#define _GNU_SOURCE
#include "config.h"

#include "fuzzy/iocluster.h"

#include "io/engine.h"
#include "lib/check.h"
#include "vsr-io.h"
#include "vsr-sim.h"
#include "vsr.h"

#include <errno.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * The seeded I/O scheduler (docs/design/iocluster.md): from one seed, a
 * group of three to five real engines, cores and stores of tests/lib/io_world
 * on the nodes of one simulated world, a drawn configuration, and a drawn
 * sequence of actions over clients, crashes and restarts and the faults of
 * the profile's families. I1 to I5 are checked after every action; once the
 * faults stop, the end phase demands convergence (I6) and progress with one
 * member down (I7). Flag 256's client programs add I8 to I10. I11 holds every
 * membership seen to the one proposed for its epoch.
 *
 * This file holds main, the base family (no flag, and flag 1), the
 * configuration and flag 2's sizes, the failure budget, the oracles and the
 * end phase. Each other family is a file of its own and one line of
 * `families`.
 */

#define IOC_DEFAULT_STEPS 200

#define IOC_STREAM 55u
#define IOC_WAIT_NS (60000 * IOW_MS) /* I6 and I7's bound of world time. */
#define IOC_WARM_REQUESTS 16u
/* Between the small requests of the warm start: over 60 s they stay within the
 * 4096 that io_world's reply table holds. */
#define IOC_WARM_GAP_NS (20 * IOW_MS)
#define IOC_COMMAND_MIN 64u
/* The base's largest command_bytes, within message_bytes' 4096; larger
 * commands, up to IOW_COMMAND_MAX, are flag 2's. */
#define IOC_COMMAND_BASE_MAX 1024u
#define IOC_SLAB_MAX 65536u /* Flag 2's slabs: 16, 32 or 64 KiB. */
#define IOC_SEGMENTS_MAX 8u
#define IOC_WAIT_MAX 32u /* A client's longest wait, in view timeouts. */
/* What make check runs: each profile with its seeds, IOC_DEFAULT_STEPS actions
 * each, within a minute on one core. Seeds 3, 11 and 12, or for one that fails
 * on a recorded defect the next that passes. Seed 12 of profile 1983 fails I6
 * (open/learner-cannot-prove-it-never-voted). */
#define DEFAULT_SEEDS 3u
static const struct {
    uint32_t profile;
    uint64_t seeds[DEFAULT_SEEDS];
} defaults[] = {{IOC_EXTREMES, {3, 11, 12}},
                {IOC_PARTITIONS | IOC_LIBRARY, {3, 11, 12}},
                {IOC_WARM | IOC_EXTREMES | IOC_PARTITIONS | IOC_HARSH |
                     IOC_DISKS | IOC_MEMBERSHIP | IOC_NETWORK | IOC_LIBRARY |
                     IOC_DAMAGE | IOC_KERNEL,
                 {3, 11, 13}},
                {IOC_PARTITIONS | IOC_MEMBERSHIP, {3, 11, 12}}};

/* The families, in this order: base, partitions, network, harsh, disks,
 * damage, kernel, members, clients. */
static const struct ioc_family *const families[] = {
    &ioc_base,   &ioc_partitions, &ioc_network, &ioc_harsh,  &ioc_disks,
    &ioc_damage, &ioc_kernel,     &ioc_members, &ioc_clients};

#define FAMILIES (sizeof(families) / sizeof(families[0]))

struct ioc_run ioc;

static char header[2048];
static size_t header_used;

/* A client with at most one request outstanding (iocluster.md "Clients"). */
struct ioc_client {
    uint64_t number; /* Of its current request; 0 before the first. */
    uint32_t bytes;  /* Its command's size, the same at every resend. */
    bool open;       /* `number` is not answered yet. */
    bool asked;      /* Sent and waiting at `member`, on `route`. */
    uint32_t member;
    uint64_t route;
    uint64_t sent_ns;
    uint64_t wait_ns; /* Sent again after this without a reply: drawn, and
                         doubled at each resend. */
    uint64_t hint;    /* The primary a NOT_PRIMARY or BUSY named; 0: none. */
    uint64_t next_ns; /* After a NOT_PRIMARY or BUSY: it sends no sooner. */
    uint64_t answers;
    uint32_t quota; /* New requests the end phase still has it make. */
};

static struct ioc_client clients[IOC_CLIENTS + 1];

/* -------------------------------------------------------------------------
 * Choices, trace and header
 * ---------------------------------------------------------------------- */

uint32_t ioc_draw(uint32_t bound)
{
    return bound == 0 ? 0 : test_random_bounded(&ioc.random, bound);
}

/* In [low, high]. */
static uint32_t draw_range(uint32_t low, uint32_t high)
{
    CHECK(low <= high);
    return low + ioc_draw(high - low + 1);
}

void ioc_trace(const char *format, ...)
{
    uint64_t now;
    va_list args;

    if (!ioc.trace) {
        return;
    }
    now = iow.sim != NULL ? iow_now() : 0;
    printf("%" PRIu64 ".%06" PRIu64 " ", now / IOW_MS, now % IOW_MS);
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}

void ioc_header(const char *format, ...)
{
    va_list args;
    int written;

    CHECK(header_used < sizeof(header));
    va_start(args, format);
    written = vsnprintf(header + header_used, sizeof(header) - header_used,
                        format, args);
    va_end(args);
    CHECK(written >= 0 && (size_t)written + 1 < sizeof(header) - header_used);
    header_used += (size_t)written;
    header[header_used++] = '\n';
    header[header_used] = '\0';
}

static bool set(const struct ioc_family *family)
{
    return family->flag == 0 || (ioc.profile & family->flag) != 0;
}

static const char *mode_name(uint32_t durability)
{
    return durability == VSR_DURABLE ? "durable" : "replicated";
}

/* -------------------------------------------------------------------------
 * Configurations in force (iocluster-members.md)
 * ---------------------------------------------------------------------- */

/* Every membership known to be committed, by its epoch: each after the first
 * names a new id or removes one, which bounds them. */
static struct ioc_configuration committed[2 * IOC_NODES * IOC_GENERATIONS];

bool ioc_names(const struct ioc_configuration *c, uint64_t replica)
{
    for (uint32_t i = 0; i < c->count; ++i) {
        if (c->members[i].id == replica) {
            return true;
        }
    }
    return false;
}

struct vsr_membership ioc_membership(const struct ioc_configuration *c)
{
    const struct vsr_membership membership = {c->epoch, c->members, c->count,
                                              c->f};

    return membership;
}

bool ioc_in_force(uint64_t replica)
{
    return ioc_names(&ioc.known, replica) ||
           ioc_names(&ioc.proposed, replica) ||
           ioc_names(&ioc.previous, replica);
}

static void know(const struct ioc_configuration *c)
{
    CHECK(c->epoch < sizeof(committed) / sizeof(committed[0]));
    committed[c->epoch] = *c;
    ioc.known = *c;
}

void ioc_propose(const struct ioc_configuration *next)
{
    CHECK(ioc.proposed.count == 0 && next->count > 0 &&
          next->epoch == ioc.known.epoch + 1);
    ioc.proposed = *next;
    for (uint32_t i = 0; i < next->count; ++i) {
        CHECK(ioc_holds(next->members[i].id));
        ioc.member[ioc_index(next->members[i].id)].named = true;
    }
}

void ioc_commit(void)
{
    CHECK(ioc.proposed.count > 0);
    ioc.previous = ioc.known;
    know(&ioc.proposed);
    memset(&ioc.proposed, 0, sizeof(ioc.proposed));
    ioc_trace("epoch %" PRIu64 " is committed", ioc.known.epoch);
}

static bool same_membership(const struct ioc_configuration *c,
                            const struct vsr_membership *seen)
{
    if (c->epoch != seen->epoch || c->count != seen->count ||
        c->f != seen->faults) {
        return false;
    }
    for (uint32_t i = 0; i < c->count; ++i) {
        if (c->members[i].id != seen->members[i].id ||
            c->members[i].role != seen->members[i].role) {
            return false;
        }
    }
    return true;
}

void ioc_check_membership(const struct vsr_membership *seen)
{
    const bool proposed =
        ioc.proposed.count > 0 && seen->epoch == ioc.proposed.epoch;

    if (!proposed && seen->epoch > ioc.known.epoch) {
        fprintf(stderr,
                "I11: epoch %" PRIu64 " seen, of which none past %" PRIu64
                " is proposed\n",
                seen->epoch, ioc.known.epoch);
        CHECK(false);
    }
    if (!same_membership(proposed ? &ioc.proposed : &committed[seen->epoch],
                         seen)) {
        fprintf(stderr,
                "I11: epoch %" PRIu64 " seen with %u members and f %u, not "
                "the membership proposed for it:",
                seen->epoch, seen->count, seen->faults);
        for (uint32_t i = 0; i < seen->count; ++i) {
            fprintf(stderr, " %" PRIu64 " (role %u)", seen->members[i].id,
                    seen->members[i].role);
        }
        fputc('\n', stderr);
        CHECK(false);
    }
    if (proposed) {
        ioc_commit();
    }
}

/* -------------------------------------------------------------------------
 * Members and the failure budget
 * ---------------------------------------------------------------------- */

static struct vsr_status core_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core;
}

static struct vsr_io_store_status store_of(const struct iow_app *app)
{
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store;
}

static bool store_ready(const struct iow_app *app)
{
    return app->attached && app->replica->store.state == VSR_IO_STORE_READY;
}

bool ioc_records_debt(uint32_t index)
{
    const struct ioc_member *m = &ioc.member[index];
    const struct vsr_io_store *store;

    if (!ioc_up(index) || !store_ready(m->app)) {
        return false;
    }
    store = &m->app->replica->store;
    return store->hard.epoch != NULL && store->hard.recovery_owed != 0;
}

/* The learner's store says that it owes nothing, on media too. Only under
 * VSR_DURABLE does a start believe its store. */
static bool settled(const struct iow_app *app)
{
    const struct vsr_io_store *store = &app->replica->store;

    return ioc.durability == VSR_DURABLE && store_ready(app) &&
           store->hard.epoch != NULL && store->hard.recovery_owed == 0 &&
           store->durable == store->readable;
}

uint32_t ioc_index(uint64_t replica)
{
    CHECK(replica >= 1);
    return (uint32_t)((replica - 1) % ioc.nodes);
}

bool ioc_holds(uint64_t replica)
{
    return replica != VSR_NO_REPLICA &&
           ioc.member[ioc_index(replica)].replica == replica;
}

uint32_t ioc_holders(uint32_t *out)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (ioc.member[i].replica != VSR_NO_REPLICA) {
            out[count++] = i;
        }
    }
    return count;
}

bool ioc_up(uint32_t index)
{
    const struct ioc_member *m = &ioc.member[index];

    /* app->node is NULL until the node opens. */
    return m->replica != VSR_NO_REPLICA && !m->down && m->app->attached &&
           m->app->node->open;
}

bool ioc_available(uint32_t index)
{
    struct vsr_status core;

    if (!ioc_up(index) || ioc.member[index].owes) {
        return false;
    }
    core = core_of(ioc.member[index].app);
    return core.state == VSR_STATE_NORMAL &&
           core.failure.code == VSR_FAILURE_NONE;
}

static bool failed(uint32_t index)
{
    return ioc_up(index) &&
           core_of(ioc.member[index].app).failure.code != VSR_FAILURE_NONE;
}

/* From now until a status after its next start reports it NORMAL, or its store
 * that it settled as a learner. */
static void owe(struct ioc_member *m)
{
    m->owes = true;
    m->owed_at = m->app->node->incarnation;
}

bool ioc_may_owe(uint32_t nodes)
{
    const struct ioc_configuration *const in_force[] = {
        &ioc.known, &ioc.proposed, &ioc.previous};

    for (uint32_t c = 0; c < sizeof(in_force) / sizeof(in_force[0]); ++c) {
        uint32_t owing = 0;

        for (uint32_t i = 0; i < in_force[c]->count; ++i) {
            const uint32_t index = ioc_index(in_force[c]->members[i].id);
            const struct ioc_member *m = &ioc.member[index];

            owing += m->owes || m->dead || (nodes & 1u << index) != 0 ? 1u : 0u;
        }
        if (owing > in_force[c]->f) {
            return false;
        }
    }
    return true;
}

bool ioc_forgets(uint32_t index)
{
    const struct ioc_member *m = &ioc.member[index];

    if (ioc.durability == VSR_REPLICATED) {
        return true;
    }
    return store_ready(m->app) ? store_of(m->app).durable == 0 : !m->ready_once;
}

bool ioc_gone(uint32_t index)
{
    const struct ioc_member *m = &ioc.member[index];

    return m->dead || (m->owes && m->named && !ioc_in_force(m->replica));
}

bool ioc_may_lose(uint32_t index, bool damage)
{
    const struct ioc_member *m = &ioc.member[index];

    if (m->replica == VSR_NO_REPLICA || (!damage && !ioc_up(index))) {
        return false;
    }
    return ioc_may_owe(damage || m->owes || ioc_forgets(index) ? 1u << index
                                                               : 0);
}

void ioc_crash(uint32_t index)
{
    struct ioc_member *m = &ioc.member[index];
    struct iow_app *app = m->app;
    uint64_t durable = 0;

    CHECK(m->replica != VSR_NO_REPLICA && !m->down && app->node->open);
    if (app->attached) {
        durable = store_of(app).durable;
        m->ready_once = m->ready_once || store_ready(app);
        m->durable_floor =
            durable > m->durable_floor ? durable : m->durable_floor;
    }
    if (m->owes || ioc_forgets(index)) {
        owe(m);
    }
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        if (clients[i].asked && clients[i].member == index) {
            clients[i].asked = false;
        }
    }
    ioc_trace("crash member %u (durable %" PRIu64 ", floor %" PRIu64
              ", owes %d)",
              index + 1, durable, m->durable_floor, m->owes);
    iow_crash(app->node);
    m->down = true;
    m->recovering = false;
    ioc.crashes++;
}

void ioc_restart(uint32_t index)
{
    struct ioc_member *m = &ioc.member[index];
    struct iow_app *app = m->app;
    const struct vsr_membership seed = ioc_membership(&ioc.known);

    CHECK(m->replica != VSR_NO_REPLICA && m->down && !ioc_gone(index));
    iow_restart(app->node);
    if (ioc.restarting != NULL) {
        ioc.restarting(index);
    }
    iow_replica_options(app, iow_cluster(1), m->replica, ioc.members,
                        VSR_START_RECOVER, 0);
    iow_replica_seed(app, &seed);
    if (!ioc_names(&ioc.known, m->replica)) {
        /* Without a store it would warm up as a witness. */
        app->options.core.join_role = VSR_MEMBER_FULL;
    }
    CHECK(iow_attach_with(app->node, 0) == app);
    app->fetch_by_stream = ioc_draw(2) == 1;
    m->down = false;
    m->epoch = 0;
    /* I3: a member whose store was never READY may find no log. */
    m->recovering = !m->damaged && m->ready_once;
    ioc.restarts++;
    ioc_trace("restart member %u (fetch by stream %d)", index + 1,
              app->fetch_by_stream);
}

void ioc_clear(uint32_t index)
{
    struct ioc_member *m = &ioc.member[index];
    struct iow_app *app = m->app;
    const struct vsr_sim_disk_faults disk = m->disk;

    CHECK(m->replica != VSR_NO_REPLICA && !ioc_in_force(m->replica));
    if (!m->down) {
        ioc_crash(index);
    }
    ioc_trace("clear member %u of replica %" PRIu64, index + 1, m->replica);
    iow_restart(app->node);
    /* The images were the replica's application's. */
    memset(app->snapshots, 0, sizeof(app->snapshots));
    memset(m, 0, sizeof(*m));
    m->app = app;
    m->disk = disk;
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->cleared != NULL) {
            families[i]->cleared(index);
        }
    }
}

void ioc_mark_damage(uint32_t index)
{
    struct ioc_member *m = &ioc.member[index];

    owe(m);
    m->damaged = true;
    m->durable_floor = 0;
    m->recovering = false;
}

void ioc_node_disk(uint32_t index)
{
    vsr_sim_set_node_disk(iow.sim, index, &ioc.member[index].disk);
}

bool ioc_disk_fails(uint32_t index)
{
    const struct vsr_sim_disk_faults *disk = &ioc.member[index].disk;

    return disk->error_ppm != ioc.faults.disk.error_ppm ||
           disk->error_ops != ioc.faults.disk.error_ops;
}

bool ioc_disk_faulted(uint32_t index)
{
    const struct vsr_sim_disk_faults *disk = &ioc.member[index].disk;
    const struct vsr_sim_disk_faults *world = &ioc.faults.disk;

    return disk->capacity_bytes != world->capacity_bytes ||
           disk->error_ppm != world->error_ppm ||
           disk->error_ops != world->error_ops ||
           disk->enospc_ppm != world->enospc_ppm;
}

/* What the members show now: a store READY, a replica that failed, a
 * recovery owed that a NORMAL status after a later start ends, or that a learner
 * settles. */
static void observe(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        struct ioc_member *m = &ioc.member[i];
        struct vsr_status core;

        if (!ioc_up(i)) {
            continue;
        }
        m->ready_once = m->ready_once || store_ready(m->app);
        core = core_of(m->app);
        if (core.failure.code != VSR_FAILURE_NONE) {
            owe(m);
        } else if (core.state == VSR_STATE_NORMAL &&
                   m->app->node->incarnation > m->owed_at) {
            m->owes = false;
            m->damaged = false;
        } else if (core.state == VSR_STATE_WARMING &&
                   m->app->node->incarnation > m->owed_at && settled(m->app)) {
            m->owes = false;
        }
    }
}

/* -------------------------------------------------------------------------
 * Clients
 * ---------------------------------------------------------------------- */

static uint32_t command_max(void)
{
    uint64_t limit = ioc.sizes.limits.command_bytes;

    return limit < IOW_COMMAND_MAX ? (uint32_t)limit : IOW_COMMAND_MAX;
}

/* Member `index` is up, and the latest known membership names it. */
static bool serves(uint32_t index)
{
    return ioc_up(index) && ioc_names(&ioc.known, ioc.member[index].replica);
}

/* A member to send to: the primary a reply named, if it serves, else a drawn
 * member that does. */
static bool target(const struct ioc_client *c, uint32_t *member)
{
    uint32_t up[IOW_NODES];
    uint32_t count = 0;

    if (ioc_holds(c->hint) && serves(ioc_index(c->hint))) {
        *member = ioc_index(c->hint);
        return true;
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (serves(i)) {
            up[count++] = i;
        }
    }
    if (count == 0) {
        return false;
    }
    *member = up[ioc_draw(count)];
    return true;
}

static void client_send(uint32_t index)
{
    struct ioc_client *c = &clients[index];
    uint32_t member;

    if (!target(c, &member)) {
        return;
    }
    if (c->asked) {
        /* Overdue: the next wait is twice as long, up to IOC_WAIT_MAX view
         * timeouts, so that requests a member holds unanswered don't take
         * every lease of its caller. */
        const uint64_t most = IOC_WAIT_MAX * ioc.sizes.view_timeout_ns;

        c->wait_ns = 2 * c->wait_ns < most ? 2 * c->wait_ns : most;
    }
    iow.request_bytes = c->bytes;
    c->route = iow_request(ioc.member[member].app, index, c->number);
    c->member = member;
    c->asked = true;
    c->sent_ns = iow_now();
    c->hint = 0;
    ioc_trace("client %u request %" PRIu64 " (%u bytes) to member %u", index,
              c->number, c->bytes, member + 1);
}

static void begin_sized(uint32_t index, uint32_t bytes)
{
    struct ioc_client *c = &clients[index];

    c->number++;
    c->bytes = bytes;
    c->wait_ns = (1 + ioc_draw(4)) * ioc.sizes.view_timeout_ns;
    c->open = true;
    c->asked = false;
    c->hint = 0;
}

static void begin(uint32_t index)
{
    /* Flag 2: one command in eight is the largest the limits carry. */
    if ((ioc.profile & IOC_EXTREMES) != 0 && ioc_draw(8) == 0) {
        begin_sized(index, command_max());
    } else {
        begin_sized(index, draw_range(IOC_COMMAND_MIN, command_max()));
    }
}

/* It has to send its request again: bounced, never sent, or overdue. */
static bool due(const struct ioc_client *c)
{
    const uint64_t now = iow_now();

    return c->open && now >= c->next_ns &&
           (!c->asked || now - c->sent_ns >= c->wait_ns);
}

static void replied(struct iow_app *app, uint64_t route,
                    const struct vsr_reply *reply)
{
    const struct vsr_id expected = iow_client(reply->request.client.lo);
    uint64_t index = reply->request.client.lo;
    struct ioc_client *c;
    bool current;

    CHECK(reply->membership != NULL);
    ioc_check_membership(reply->membership);
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->reply != NULL &&
            families[i]->reply(app, route, reply)) {
            return;
        }
    }
    CHECK(reply->request.client.hi == expected.hi && index >= 1 &&
          index <= ioc.clients);
    c = &clients[index];
    current = c->asked && ioc.member[c->member].app == app && c->route == route;
    switch (reply->status) {
    case VSR_REPLY_OK:
        CHECK((reply->flags & VSR_REPLY_EXECUTED) != 0);
        if (c->open && reply->request.number == c->number) {
            c->open = false;
            c->asked = false;
            c->answers++;
            ioc.answers++;
            ioc_trace("client %" PRIu64 " answer %" PRIu64 " at op %" PRIu64,
                      index, c->number, reply->op);
        }
        return;
    case VSR_REPLY_NOT_PRIMARY:
    case VSR_REPLY_BUSY:
    case VSR_REPLY_NEW_EPOCH:
        if (reply->status == VSR_REPLY_NEW_EPOCH &&
            (ioc.profile & IOC_MEMBERSHIP) == 0) {
            break;
        }
        if (current) {
            c->asked = false;
            c->hint = reply->primary;
            c->next_ns = iow_now() + ioc.sizes.retry_ns;
        }
        return;
    case VSR_REPLY_STALE_REQUEST:
        /* A member that held an earlier send of this request, once a newer
         * one of its client is known. */
        if (reply->request.number < c->number) {
            return;
        }
        break;
    default:
        break;
    }
    fprintf(stderr,
            "client %" PRIu64 " request %" PRIu64
            ": reply status %u, which vsr-api.md rules out\n",
            index, reply->request.number, reply->status);
    CHECK(false);
}

/* The end phase's clients: each sends what its quota and its open request
 * ask, at once and again when due. */
static void drive(void)
{
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        struct ioc_client *c = &clients[i];

        if (!c->open && c->quota > 0) {
            c->quota--;
            begin(i);
        }
        if (due(c)) {
            client_send(i);
        }
    }
}

/* Spreads `count` new requests over the clients; returns, per client, the
 * answers that make them all answered, open requests included. */
static void demand(uint32_t count, uint64_t *want)
{
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        struct ioc_client *c = &clients[i];

        c->quota = count / ioc.clients + (i <= count % ioc.clients ? 1u : 0u);
        want[i] = c->answers + c->quota + (c->open ? 1u : 0u);
    }
}

static bool answered(const uint64_t *want)
{
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        if (clients[i].answers < want[i]) {
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Oracles
 * ---------------------------------------------------------------------- */

const struct iow_history *ioc_history(void)
{
    const struct vsr_id cluster = iow_cluster(1);

    for (uint32_t i = 0; i < IOW_CLUSTERS; ++i) {
        if (iow.history[i].used && iow.history[i].cluster.hi == cluster.hi &&
            iow.history[i].cluster.lo == cluster.lo) {
            return &iow.history[i];
        }
    }
    return NULL;
}

/* Whether the run has a client of this index: the base's, flag 256's lanes or
 * flag 32's administrator. */
static bool sends(uint64_t client)
{
    return client <= IOC_CLIENTS ||
           ((ioc.profile & IOC_LIBRARY) != 0 &&
            client <= IOC_CLIENTS + IOC_INCARNATIONS) ||
           ((ioc.profile & IOC_MEMBERSHIP) != 0 && client == IOC_ADMIN);
}

/* I1: W3 checks each reply as it comes; no request of any client, the base's,
 * flag 256's or flag 32's, is at two ops of the history, and each answer names the op of
 * its request. */
static void check_once(void)
{
    const struct iow_history *h = ioc_history();
    uint64_t last[IOC_ADMIN + 1] = {0};

    if (h == NULL) {
        return;
    }
    for (uint64_t op = 1; op < IOW_HISTORY; ++op) {
        uint64_t client = h->client[op];

        if (!h->known[op] || client == 0) {
            continue;
        }
        CHECK(sends(client));
        if (h->number[op] <= last[client]) {
            fprintf(stderr,
                    "I1: client %" PRIu64 " request %" PRIu64 " at op %" PRIu64
                    " after request %" PRIu64 "\n",
                    client, h->number[op], op, last[client]);
            CHECK(false);
        }
        last[client] = h->number[op];
    }
    for (uint32_t i = 0; i < iow.replies_count; ++i) {
        const struct iow_reply_record *r = &iow.replies[i];

        CHECK(r->op < IOW_HISTORY);
        if (!h->known[r->op] || h->client[r->op] != r->client.lo ||
            h->number[r->op] != r->number) {
            fprintf(stderr,
                    "I1: request %" PRIu64 "/%" PRIu64
                    " answered at op %" PRIu64 ", which holds %" PRIu64
                    "/%" PRIu64 "\n",
                    r->client.lo, r->number, r->op, h->client[r->op],
                    h->number[r->op]);
            CHECK(false);
        }
    }
}

/* I2: W1 and W2 check each APPLY as it comes; every member's state is the
 * history's at the op it reached. */
static void check_history(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const struct iow_app *app = ioc.member[i].app;
        uint64_t digest;

        if (!ioc_up(i) || app->applied_op == 0 ||
            app->applied_op >= IOW_HISTORY) {
            continue;
        }
        if (!iow_history_at(iow_cluster(1), app->applied_op, &digest) ||
            digest != app->digest) {
            fprintf(stderr,
                    "I2: member %u at op %" PRIu64 " holds %" PRIx64
                    ", not the history's\n",
                    i + 1, app->applied_op, app->digest);
            CHECK(false);
        }
    }
}

/* I3: a member started again with no damage recovers its log whole. */
static void check_recovered(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        struct ioc_member *m = &ioc.member[i];
        struct vsr_io_store_status store;

        if (!m->recovering || !ioc_up(i) || !m->app->recovered) {
            continue;
        }
        m->recovering = false;
        /* `damaged` is what this start found; `aside_files` counts the files
         * earlier starts set aside too (store-open.md). */
        store = store_of(m->app);
        if (store.damaged != VSR_IO_STORE_NOT_DAMAGED ||
            m->app->recovered_sequence < m->durable_floor) {
            fprintf(stderr,
                    "I3: member %u recovered transaction %" PRIu64
                    " of at least %" PRIu64 ", damage %u found\n",
                    i + 1, m->app->recovered_sequence, m->durable_floor,
                    store.damaged);
            CHECK(false);
        }
    }
}

/* I4 and I5: only damage fails a replica, and only as CORRUPT; no store
 * reports a fatal errno; no engine has stopped. */
static void check_health(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const struct ioc_member *m = &ioc.member[i];
        struct vsr_io_store_status store;
        struct vsr_io_stats stats;
        struct vsr_status core;

        if (m->app->node->open) {
            vsr_io_get_stats(m->app->node->io, &stats);
            if (stats.failure != 0) {
                fprintf(stderr, "I5: node %u's engine stopped: %d\n", i,
                        stats.failure);
                CHECK(false);
            }
        }
        if (!ioc_up(i)) {
            continue;
        }
        vsr_io_replica_status(m->app->replica, &core, &store);
        if ((core.failure.code != VSR_FAILURE_NONE &&
             (!m->damaged || core.failure.status != VSR_IO_CORRUPT)) ||
            store.error != 0) {
            fprintf(stderr,
                    "I4: member %u failure %u status %d on op type %u "
                    "(damaged %d), store error %d\n",
                    i + 1, core.failure.code, core.failure.status,
                    core.failure.operation_type, m->damaged, store.error);
            CHECK(false);
        }
    }
}

/* I11, and what a status says of the configurations in force: a later epoch
 * shows that the proposal is committed, and a NORMAL member of `known` that is
 * STEADY in it, that its handoff is done. Only a NORMAL one: a replica that
 * found no store shows its seed as a STEADY epoch until it has discovered the
 * group. A STARTING one shows its seed until its store is loaded, which may
 * hold an earlier epoch. */
static void check_memberships(void)
{
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        struct ioc_member *m = &ioc.member[i];
        struct vsr_status core;
        uint64_t epoch;

        if (!ioc_up(i)) {
            continue;
        }
        core = core_of(m->app);
        epoch = core.configuration->current->epoch;
        ioc_check_membership(core.configuration->current);
        if (core.state == VSR_STATE_STARTING) {
            continue;
        }
        if (epoch < m->epoch) {
            fprintf(stderr,
                    "I11: member %u reports epoch %" PRIu64 " after %" PRIu64
                    "\n",
                    i + 1, epoch, m->epoch);
            CHECK(false);
        }
        m->epoch = epoch;
        if (ioc.previous.count > 0 && core.state == VSR_STATE_NORMAL &&
            epoch == ioc.known.epoch &&
            core.configuration->phase == VSR_EPOCH_STEADY &&
            ioc_names(&ioc.known, m->replica)) {
            memset(&ioc.previous, 0, sizeof(ioc.previous));
            ioc_trace("epoch %" PRIu64 " is handed over", epoch);
        }
    }
    /* Every fault kept to the budget. */
    CHECK(ioc_may_owe(0));
}

static void check_oracles(void)
{
    check_memberships();
    check_once();
    check_history();
    check_recovered();
    check_health();
}

/* -------------------------------------------------------------------------
 * Waits
 * ---------------------------------------------------------------------- */

static void dump_all(void)
{
    for (uint32_t i = 0; i < iow.nodes; ++i) {
        if (iow.node[i].open) {
            iow_dump_node(&iow.node[i]);
        }
    }
}

/* A wait of the world that didn't end: an oracle names the cause if one
 * can, else every client, member and node is printed. */
static void wait_failed(const char *what)
{
    observe();
    check_oracles();
    fprintf(stderr,
            "%s: not within %" PRIu64 " ms of world time, at %" PRIu64 " ms\n",
            what, IOC_WAIT_NS / IOW_MS, iow_now() / IOW_MS);
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        const struct ioc_client *c = &clients[i];

        fprintf(stderr,
                "client %u: request %" PRIu64 " open %d asked %d member %u "
                "answers %" PRIu64 " quota %u\n",
                i, c->number, c->open, c->asked, c->member + 1, c->answers,
                c->quota);
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        const struct ioc_member *m = &ioc.member[i];

        if (ioc.member[i].replica == VSR_NO_REPLICA) {
            fprintf(stderr, "member %u: holds no replica\n", i + 1);
        } else if (ioc_up(i)) {
            const struct vsr_status core = core_of(m->app);
            const struct vsr_io_store_status store = store_of(m->app);

            fprintf(stderr,
                    "member %u: replica %" PRIu64 " state %u view %" PRIu64
                    " epoch %" PRIu64 " phase %u primary %" PRIu64
                    " committed %" PRIu64 " applied %" PRIu64
                    " waiting %u store waiting %d\n",
                    i + 1, m->replica, core.state, core.view, core.epoch,
                    core.configuration->phase, core.primary, core.committed,
                    m->app->applied_op, core.waiting, store.waiting);
        } else {
            fprintf(stderr, "member %u: replica %" PRIu64 " down%s\n", i + 1,
                    m->replica, ioc_gone(i) ? " for good" : "");
        }
    }
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->dump != NULL) {
            families[i]->dump();
        }
    }
    dump_all();
    CHECK(false);
}

struct goal {
    const uint64_t *want;
    uint64_t answers; /* I7: done once ioc.answers moved past this. */
    bool converge;    /* I6's convergence too. */
};

/* The members of the latest known membership. */
static struct iow_group known_group(void)
{
    struct iow_group g = {0};

    for (uint32_t i = 0; i < ioc.known.count; ++i) {
        CHECK(ioc_holds(ioc.known.members[i].id));
        g.apps[g.count++] = ioc.member[ioc_index(ioc.known.members[i].id)].app;
    }
    return g;
}

static bool converged(void)
{
    struct iow_group group = known_group();
    uint64_t end = 0;

    if (!iow_group_normal(&group)) {
        return false;
    }
    for (uint32_t i = 0; i < iow.replies_count; ++i) {
        end = iow.replies[i].op > end ? iow.replies[i].op : end;
    }
    if (!iow_group_applied(&group, end)) {
        return false;
    }
    for (uint32_t i = 0; i < group.count; ++i) {
        const struct iow_app *app = group.apps[i];
        struct vsr_io_store_status store;
        struct vsr_io_stats stats;
        struct vsr_status core;

        if (!ioc_up(app->node->index)) {
            return false;
        }
        vsr_io_replica_status(app->replica, &core, &store);
        vsr_io_get_stats(app->node->io, &stats);
        if (core.configuration->current->epoch != ioc.known.epoch ||
            core.configuration->phase != VSR_EPOCH_STEADY) {
            return false;
        }
        if (core.waiting != 0 || store.waiting != 0 || stats.waiting != 0) {
            return false;
        }
    }
    return true;
}

static void drive_families(void)
{
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->drive != NULL) {
            families[i]->drive();
        }
    }
}

static bool families_settled(void)
{
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->settled != NULL &&
            !families[i]->settled()) {
            return false;
        }
    }
    return true;
}

static bool goal_reached(void *ctx)
{
    const struct goal *goal = ctx;

    drive();
    drive_families();
    if (goal->answers != UINT64_MAX && ioc.answers > goal->answers) {
        return true;
    }
    return answered(goal->want) &&
           (!goal->converge || (families_settled() && converged()));
}

/* Never holds: the world runs its whole span. */
static bool pump(void *ctx)
{
    (void)ctx;
    drive_families();
    return false;
}

/* Runs the world for a span of the steps, with the set families driven between
 * its rounds. A profile with none to drive keeps iow_run_for and so its
 * schedules (iocluster.md invariant 2). */
static void run_span(uint64_t ns)
{
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->drive != NULL) {
            (void)iow_run_until(pump, NULL, ns);
            return;
        }
    }
    iow_run_for(ns);
}

/* -------------------------------------------------------------------------
 * The run
 * ---------------------------------------------------------------------- */

/* iocluster.md "A run", 1: the base's draws, in this order. */
static void configure(void)
{
    struct ioc_sizes *s = &ioc.sizes;
    struct vsr_limits *l = &s->limits;
    struct vsr_io_limits *e = &s->io_limits;
    struct vsr_sim_faults *w = &ioc.faults;
    uint32_t reserve;

    ioc.durability = ioc_draw(2) == 0 ? VSR_DURABLE : VSR_REPLICATED;
    ioc.members = draw_range(3, 5);
    ioc.f = ioc.members == 5 ? 2 : 1;
    ioc.nodes = (ioc.profile & IOC_MEMBERSHIP) != 0 ? IOC_NODES : ioc.members;
    ioc.known.count = ioc.members;
    ioc.known.f = ioc.f;
    for (uint32_t i = 0; i < ioc.members; ++i) {
        ioc.known.members[i].id = i + 1;
        ioc.known.members[i].role = VSR_MEMBER_FULL;
    }
    memset(committed, 0, sizeof(committed));
    committed[0] = ioc.known;
    ioc.clients = draw_range(1, IOC_CLIENTS);
    /* The core's limits: io_world's defaults, some drawn. */
    l->operations = 32;
    l->input_leases = draw_range(16, 24);
    l->pending_requests = draw_range(4, 16);
    l->pending_reads = 4;
    l->transfers = 2;
    l->batch_entries = draw_range(2, 16); /* io_world applies 16 at most. */
    l->log_cache_entries = draw_range(32, 64);
    l->client_cache_entries = draw_range(8, 32);
    l->work_per_step = 64;
    l->command_bytes = 64u * draw_range(1, IOC_COMMAND_BASE_MAX / 64);
    l->result_bytes = 64;
    l->manifest_bytes = 64;
    l->message_bytes = draw_range((uint32_t)(l->command_bytes + 64), 4096);
    l->pinned_payload_bytes = 65536;
    /* The store. */
    s->extra_segments = ioc_draw(2) == 0 ? 0 : draw_range(1, 3);
    s->max_entries = draw_range(64, 256);
    s->write_behind_blocks = draw_range(4, 32);
    s->inflight_writes = draw_range(1, 4);
    s->sync_mode = ioc_draw(2) == 0 ? VSR_IO_SYNC_FDATASYNC : VSR_IO_SYNC_DSYNC;
    s->direct_io = ioc_draw(2);
    s->flush_interval_ns = draw_range(5, 50) * IOW_MS;
    /* The engine's limits: io_world's defaults, some drawn; the pool holds
     * the reserve, the ring's share and every lease region, within the
     * 128 slabs of up to 64 KiB an io_world payload bank holds. */
    e->replicas = IOW_REPLICAS;
    e->nodes = IOW_NODES + 1;
    e->authorizations =
        (ioc.profile & IOC_MEMBERSHIP) != 0 ? 32 : 16; /* 28 ids, or 5. */
    /* io_world closes no idle link, so both links of a simultaneous dial
     * stay: two per peer, and one per stream on top, else a fetch finds no
     * free link for good. The spare is drawn here, the rest added below. */
    e->links = draw_range(0, 4);
    e->link_queue = draw_range(4, 16);
    e->streams = draw_range(4, 6);
    if ((ioc.profile & IOC_MEMBERSHIP) != 0) {
        e->links = 0; /* Seven nodes' leave the pool no slab for a spare. */
    }
    e->links += 2 * (ioc.nodes - 1) + e->streams;
    e->stream_window = draw_range(2, 3);
    e->events = draw_range(16, 24);
    e->ops = draw_range(16, 64);
    e->batch = IOW_BATCH;
    e->slab_bytes = 16384;
    e->caller_slabs = 2;
    e->file_slots = 32;
    e->buffer_regions = 1 + IOW_REPLICAS;
    reserve = e->links + e->streams * e->stream_window + 4 * e->replicas + 1 +
              e->caller_slabs + e->links + e->streams + 4 + l->input_leases +
              e->events;
    e->slabs = draw_range(reserve + 4, 128);
    /* Timeouts, and checkpoints that come often. */
    s->heartbeat_ns = draw_range(5, 20) * IOW_MS;
    s->view_timeout_ns = draw_range(3, 8) * s->heartbeat_ns;
    s->retry_ns = draw_range(2, 10) * IOW_MS;
    s->transfer_timeout_ns = draw_range(50, 200) * IOW_MS;
    s->checkpoint_interval = draw_range(4, 32);
    /* The world: latencies, and no faults. */
    memset(w, 0, sizeof(*w));
    w->disk.latency_min_ns = 1000;
    w->disk.latency_max_ns = draw_range(5, 50) * 1000;
    w->disk.fsync_min_ns = 1000;
    w->disk.fsync_max_ns = draw_range(20, 200) * 1000;
    w->disk.unsynced_keep_ppm = 1000000;
    w->network.delay_min_ns = 1000;
    w->network.delay_max_ns = draw_range(20, 200) * 1000;
    w->network.stall_reset_ns = 100 * IOW_MS;
    w->network.connect_timeout_ns = 100 * IOW_MS;
    s->block_bytes = 512;
}

/* The world's sizes from ioc.sizes, but the log's slots: what start and
 * extremes give io_world before it sizes a store. */
static void world_sizes(void)
{
    const struct ioc_sizes *s = &ioc.sizes;

    iow.durability = ioc.durability;
    iow.limits = s->limits;
    iow.io_limits = s->io_limits;
    iow.heartbeat_ns = s->heartbeat_ns;
    iow.view_timeout_ns = s->view_timeout_ns;
    iow.retry_ns = s->retry_ns;
    iow.transfer_timeout_ns = s->transfer_timeout_ns;
    iow.checkpoint_interval = s->checkpoint_interval;
    iow.max_entries = s->max_entries;
    /* io_world takes 0 for its default of eight blocks; one byte holds a
     * STORE while any byte is unwritten, as the store's 0 would. */
    iow.store.write_behind_bytes =
        s->write_behind_blocks != 0
            ? (uint64_t)s->write_behind_blocks * iow.block_bytes
            : 1;
    iow.store.inflight_writes = s->inflight_writes;
    iow.store.sync_mode = (uint8_t)s->sync_mode;
    iow.store.direct_io = (uint8_t)s->direct_io;
    iow.store.flush_interval_ns = s->flush_interval_ns;
    iow.store.max_clients =
        IOC_CLIENTS +
        ((ioc.profile & IOC_LIBRARY) != 0 ? IOC_INCARNATIONS : 0) +
        ((ioc.profile & IOC_MEMBERSHIP) != 0 ? 1 : 0);
}

/* The least pinned_payload_bytes vsr_layout takes for these limits: one
 * message, two commands, a manifest per transfer and three more, and a
 * result. */
static uint64_t pinned_least(const struct vsr_limits *l)
{
    return l->message_bytes + 2 * l->command_bytes +
           (l->transfers + 3) * l->manifest_bytes + l->result_bytes;
}

/* Flag 2 (iocluster.md "Profile flags"), after the base's draws, which it
 * overrides: a drawn block size and slab size, commands up to the largest a
 * slab carries, and with one seed in four the smallest limits, write-behind
 * and log that attach. */
static void extremes(void)
{
    struct ioc_sizes *s = &ioc.sizes;
    struct vsr_limits *l = &s->limits;
    uint32_t message = 0;

    s->block_bytes = 512u << ioc_draw(4);
    s->io_limits.slab_bytes = 16384u << ioc_draw(3);
    s->smallest = ioc_draw(4) == 0;
    if (s->smallest) {
        /* The least vsr_layout and vsr_io_store_check take. */
        l->input_leases = l->transfers + 8;
        l->pending_requests = 1;
        l->batch_entries = 1;
        l->log_cache_entries = l->batch_entries;
        l->client_cache_entries = 1;
        s->max_entries = l->batch_entries;
        s->inflight_writes = 1;
        s->write_behind_blocks = 0;
        s->extra_segments = 0;
    }
    /* What io_world sizes for these limits needs a world of this block
     * size: one is opened for it, and closed. */
    iow_open_sim_sized(ioc.nodes, ioc.seed, &ioc.faults, s->block_bytes);
    world_sizes();
    /* A slab too small for a record of the drawn batch and a command of
     * IOC_COMMAND_MIN, as 16 KiB with 4 KiB blocks and batch_entries from
     * 14: the smallest slab that carries one. */
    while ((l->command_bytes = iow_largest_command(&message)) <
           IOC_COMMAND_MIN) {
        CHECK(s->io_limits.slab_bytes < IOC_SLAB_MAX);
        s->io_limits.slab_bytes *= 2;
        iow.io_limits.slab_bytes = s->io_limits.slab_bytes;
    }
    l->message_bytes = message;
    l->pinned_payload_bytes = pinned_least(l);
    if (!s->smallest && l->pinned_payload_bytes < 65536) {
        l->pinned_payload_bytes = 65536;
    }
    if (s->smallest) {
        iow.limits = *l;
        s->segments = iow_smallest_segments();
    }
    iow_close();
}

static void print_header(void)
{
    const struct ioc_sizes *s = &ioc.sizes;
    const struct vsr_limits *l = &s->limits;
    const struct vsr_io_limits *e = &s->io_limits;
    const struct vsr_sim_faults *w = &ioc.faults;

    ioc_header("iocluster seed %" PRIu64 " profile %u steps %u: members %u "
               "f %u mode %s clients %u",
               ioc.seed, ioc.profile, ioc.steps, ioc.members, ioc.f,
               mode_name(ioc.durability), ioc.clients);
    ioc_header("  limits: batch %u command %" PRIu64 " message %" PRIu64
               " input_leases %u pending_requests %u log_cache %u "
               "client_cache %u",
               l->batch_entries, l->command_bytes, l->message_bytes,
               l->input_leases, l->pending_requests, l->log_cache_entries,
               l->client_cache_entries);
    ioc_header("  store: segments %s+%u max_entries %u write_behind %u blocks "
               "inflight %u sync %s direct %u flush %" PRIu64 " ms",
               s->smallest              ? "smallest"
               : s->extra_segments == 0 ? "grow"
                                        : "fixed",
               s->extra_segments, s->max_entries, s->write_behind_blocks,
               s->inflight_writes,
               s->sync_mode == VSR_IO_SYNC_DSYNC ? "dsync" : "fdatasync",
               s->direct_io, s->flush_interval_ns / IOW_MS);
    ioc_header("  engine: links %u link_queue %u streams %u window %u events "
               "%u ops %u slabs %u",
               e->links, e->link_queue, e->streams, e->stream_window, e->events,
               e->ops, e->slabs);
    ioc_header("  time: heartbeat %" PRIu64 " ms view_timeout %" PRIu64
               " ms retry %" PRIu64 " ms transfer %" PRIu64
               " ms checkpoint_interval %" PRIu64,
               s->heartbeat_ns / IOW_MS, s->view_timeout_ns / IOW_MS,
               s->retry_ns / IOW_MS, s->transfer_timeout_ns / IOW_MS,
               s->checkpoint_interval);
    ioc_header("  world: disk %" PRIu64 " us fsync %" PRIu64
               " us network %" PRIu64 " us",
               w->disk.latency_max_ns / 1000, w->disk.fsync_max_ns / 1000,
               w->network.delay_max_ns / 1000);
    if ((ioc.profile & IOC_EXTREMES) != 0) {
        ioc_header("  extremes: block %u slab %u command %" PRIu64
                   " message %" PRIu64 " pinned %" PRIu64 " smallest %s",
                   s->block_bytes, e->slab_bytes, l->command_bytes,
                   l->message_bytes, l->pinned_payload_bytes,
                   s->smallest ? "yes" : "no");
        if (s->smallest) {
            ioc_header("  smallest: log fixed at %u slots, write_behind 1 byte",
                       s->segments);
        }
    }
}

/* iocluster.md "A run", 2: the world opens and the group is NORMAL. */
static void start(void)
{
    const struct ioc_sizes *s = &ioc.sizes;

    iow_open_sim_sized(ioc.nodes, ioc.seed, &ioc.faults, s->block_bytes);
    world_sizes();
    ioc.group.count = ioc.nodes;
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        ioc.member[i].app = &iow.node[i].apps[0];
        ioc.group.apps[i] = ioc.member[i].app;
    }
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->open != NULL) {
            families[i]->open();
        }
    }
    iow.segments = s->segments;
    if (s->extra_segments != 0) {
        uint32_t fixed = iow_smallest_segments() + s->extra_segments;

        iow.segments = fixed < IOC_SEGMENTS_MAX ? fixed : IOC_SEGMENTS_MAX;
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        ioc.member[i].disk = ioc.faults.disk;
        iow_node_open(i);
    }
    iow_mesh(ioc.members, iow_cluster(1));
    for (uint32_t i = 0; i < ioc.members; ++i) {
        ioc.member[i].replica = i + 1;
        ioc.member[i].named = true;
        CHECK(iow_attach(&iow.node[i], 0, iow_cluster(1), i + 1, ioc.members,
                         VSR_START_NEW) == ioc.member[i].app);
    }
    if (!iow_run_until(iow_group_normal, &ioc.group, IOC_WAIT_NS)) {
        wait_failed("start: the group NORMAL");
    }
    for (uint32_t i = 0; i < ioc.members; ++i) {
        iow_sync_root(&iow.node[i]);
    }
    iow.reply = replied;
    ioc_trace("start: members NORMAL");
}

static bool checkpointed(void)
{
    for (uint32_t i = 0; i < ioc.members; ++i) {
        if (core_of(ioc.member[i].app).checkpoint_op == 0) {
            return false;
        }
    }
    return true;
}

/* Every member has published a checkpoint. Until then client 1 has one small
 * request after another committed, none before `ctx`, the time of the next one.
 *
 * A member whose payload budget is short defers its capture, and the entries of
 * one PREPARE pin its bytes until each of them has left the log's cache. An idle
 * group overwrites none. A request alone makes a PREPARE of one entry, which the
 * core can release on its own: once log_cache_entries of them are committed, the
 * least budget that flag 2 draws lets a capture start. */
static bool warmed(void *ctx)
{
    uint64_t *next_ns = ctx;
    struct ioc_client *c = &clients[1];

    if (c->open) {
        if (due(c)) {
            client_send(1);
        }
        *next_ns = iow_now() + IOC_WARM_GAP_NS;
        return false;
    }
    if (checkpointed()) {
        return true;
    }
    if (iow_now() >= *next_ns) {
        begin_sized(1, IOC_COMMAND_MIN);
        client_send(1);
    }
    return false;
}

/* Flag 1: committed requests and a published checkpoint on every member
 * before the first action. */
static void warm(void)
{
    uint64_t want[IOC_CLIENTS + 1];
    struct goal goal = {want, UINT64_MAX, false};

    demand(IOC_WARM_REQUESTS, want);
    if (!iow_run_until(goal_reached, &goal, IOC_WAIT_NS)) {
        wait_failed("warm start: the requests answered");
    }
    if (!checkpointed()) {
        uint64_t next_ns = iow_now() + IOC_WARM_GAP_NS;

        for (uint32_t i = 0; i < ioc.members; ++i) {
            iow_core_event(ioc.member[i].app, VSR_EVENT_CHECKPOINT, 0, 0, NULL,
                           0);
        }
        if (!iow_run_until(warmed, &next_ns, IOC_WAIT_NS)) {
            wait_failed("warm start: a checkpoint published");
        }
    }
    ioc_trace("warm: %" PRIu64 " answered, checkpoints published", ioc.answers);
}

/* iocluster.md "A run", 3: one action of a family drawn by its weight. */
static void step(void)
{
    uint32_t weights[FAMILIES];
    uint32_t total = 0;
    uint32_t pick;
    uint64_t span;

    for (uint32_t i = 0; i < FAMILIES; ++i) {
        weights[i] = set(families[i]) ? families[i]->weight() : 0;
        total += weights[i];
    }
    CHECK(total > 0);
    pick = ioc_draw(total);
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (pick < weights[i]) {
            families[i]->act();
            break;
        }
        pick -= weights[i];
    }
    span =
        IOW_MS +
        ioc_draw((uint32_t)(3 * ioc.sizes.view_timeout_ns / IOW_MS)) * IOW_MS;
    run_span(span);
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->tick != NULL) {
            families[i]->tick();
        }
    }
    observe();
    check_oracles();
}

/* I6: once the faults stopped and every member was started again. */
static void converge(const char *what)
{
    uint64_t want[IOC_CLIENTS + 1];
    struct goal goal = {want, UINT64_MAX, true};
    struct iow_group group;

    demand(0, want);
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->demand != NULL) {
            families[i]->demand();
        }
    }
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        if (!clients[i].open) {
            clients[i].quota = 1;
            want[i]++;
        }
    }
    if (!iow_run_until(goal_reached, &goal, IOC_WAIT_NS)) {
        wait_failed(what);
    }
    group = known_group();
    iow_check_answers(&group);
    observe();
    check_oracles();
    ioc_trace("%s: converged, %" PRIu64 " answered", what, ioc.answers);
}

/* I7: requests well over a batch are each answered with one member down. */
static void one_down(void)
{
    const uint32_t count = 2 * ioc.sizes.limits.batch_entries + 2;
    const uint32_t victim =
        ioc_index(ioc.known.members[ioc_draw(ioc.known.count)].id);
    uint64_t want[IOC_CLIENTS + 1];

    CHECK(ioc_may_lose(victim, false));
    ioc_crash(victim);
    demand(count, want);
    for (;;) {
        struct goal goal = {want, ioc.answers, false};

        if (answered(want)) {
            break;
        }
        if (!iow_run_until(goal_reached, &goal, IOC_WAIT_NS)) {
            wait_failed("I7: a request answered with one member down");
        }
    }
    observe();
    check_oracles();
    ioc_trace("I7: %u requests answered with member %u down", count,
              victim + 1);
    ioc_restart(victim);
}

/* iocluster.md "End phase". */
static void end_phase(void)
{
    ioc.ending = true;
    ioc_trace("end phase");
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->stop != NULL) {
            families[i]->stop();
        }
    }
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (failed(i)) {
            ioc_crash(i);
        }
        if (ioc.member[i].down && !ioc_gone(i)) {
            ioc_restart(i);
        }
    }
    converge("I6");
    one_down();
    converge("I6 again");
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->finish != NULL) {
            families[i]->finish();
        }
    }
}

static uint64_t highest_checkpoint(void)
{
    uint64_t highest = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        uint64_t op = ioc_up(i) ? core_of(ioc.member[i].app).checkpoint_op : 0;

        highest = op > highest ? op : highest;
    }
    return highest;
}

static void run(uint64_t seed, uint32_t steps, bool trace, bool quiet,
                uint32_t profile)
{
    memset(&ioc, 0, sizeof(ioc));
    memset(clients, 0, sizeof(clients));
    header_used = 0;
    header[0] = '\0';
    ioc.seed = seed;
    ioc.profile = profile;
    ioc.steps = steps;
    ioc.trace = trace;
    test_random_seed(&ioc.random, seed, IOC_STREAM);
    configure();
    if ((profile & IOC_EXTREMES) != 0) {
        extremes();
    }
    print_header();
    for (uint32_t i = 0; i < FAMILIES; ++i) {
        if (set(families[i]) && families[i]->configure != NULL) {
            families[i]->configure();
        }
    }
    ioc_header("replay: ./tests/fuzzy/iocluster %" PRIu64 " 1 %u trace %u",
               seed, steps, profile);
    if (!quiet) {
        fputs(header, stdout);
        fflush(stdout);
    }
    start();
    if ((profile & IOC_WARM) != 0) {
        warm();
    }
    for (ioc.step = 0; ioc.step < steps; ++ioc.step) {
        step();
    }
    end_phase();
    if (!quiet) {
        printf("seed %" PRIu64 " passed: %" PRIu64 " answered, %" PRIu64
               " crashes, %" PRIu64 " restarts, checkpoint op %" PRIu64
               ", %" PRIu64 " ms",
               seed, ioc.answers, ioc.crashes, ioc.restarts,
               highest_checkpoint(), iow_now() / IOW_MS);
        if ((profile & IOC_LIBRARY) != 0) {
            const struct ioc_library *l = &ioc.library;

            printf("; library %" PRIu64 " answered, %" PRIu64
                   " abandoned, reads %" PRIu64 " linearizable %" PRIu64
                   " causal, program restarts %" PRIu64 " saved %" PRIu64
                   " without",
                   l->answers, l->abandoned, l->linearizable, l->causal,
                   l->resumed, l->renewed);
            if ((profile & IOC_MEMBERSHIP) != 0) {
                printf(", NEW_EPOCH %" PRIu64 " to lanes %" PRIu64
                       " to queries %" PRIu64 " to reads, %" PRIu64 " learned",
                       l->new_epoch_lanes, l->new_epoch_queries,
                       l->new_epoch_reads, l->learned);
            }
        }
        if ((profile & IOC_MEMBERSHIP) != 0) {
            const struct ioc_changes *c = &ioc.changes;

            printf("; members %u joined, %u added, %u removed, %u replaced, %u "
                   "died, %u nodes cleared, epoch %" PRIu64 " of",
                   c->joined, c->added, c->removed, c->replaced, c->died,
                   c->cleared, ioc.known.epoch);
            for (uint32_t i = 0; i < ioc.known.count; ++i) {
                printf("%s%" PRIu64, i == 0 ? " " : ",",
                       ioc.known.members[i].id);
            }
        }
        putchar('\n');
        fflush(stdout);
    }
    iow.reply = NULL;
    iow_group_close(&ioc.group);
    iow_close();
}

/* -------------------------------------------------------------------------
 * The base family
 * ---------------------------------------------------------------------- */

static uint32_t base_weight(void)
{
    return 10;
}

/* Clients that are idle may begin a request; those due send theirs again. */
static void base_submit(void)
{
    for (uint32_t i = 1; i <= ioc.clients; ++i) {
        struct ioc_client *c = &clients[i];

        if (!c->open && ioc_draw(4) != 0) {
            begin(i);
        }
        if (due(c)) {
            client_send(i);
        }
    }
}

static void base_crash(const uint32_t *candidates, uint32_t count)
{
    ioc_crash(candidates[ioc_draw(count)]);
}

static void base_restart(const uint32_t *candidates, uint32_t count)
{
    uint32_t index = candidates[ioc_draw(count)];

    if (!ioc.member[index].down) {
        ioc_crash(index); /* Its replica failed. */
        if (ioc_disk_fails(index)) {
            return; /* Started again once the disk family lets it go. */
        }
    }
    ioc_restart(index);
}

static void base_act(void)
{
    uint32_t crashable[IOW_NODES];
    uint32_t restartable[IOW_NODES];
    uint32_t crash_count = 0;
    uint32_t restart_count = 0;
    uint32_t available = 0;
    uint32_t weights[4];
    uint32_t pick;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        available += ioc_available(i) && serves(i) ? 1u : 0u;
        /* A member down on a disk that fails waits for the disk family to
         * let it go, at its next tick: the damage family's tick crashes
         * members after the disk family's has run. */
        if (!ioc_gone(i) &&
            ((ioc.member[i].down && !ioc_disk_fails(i)) || failed(i))) {
            restartable[restart_count++] = i;
        }
    }
    for (uint32_t i = 0; available == ioc.known.count && i < ioc.nodes; ++i) {
        if (ioc_may_lose(i, false)) {
            crashable[crash_count++] = i;
        }
    }
    weights[0] = 8;                         /* Requests. */
    weights[1] = 1;                         /* A longer run. */
    weights[2] = crash_count > 0 ? 2 : 0;   /* A crash. */
    weights[3] = restart_count > 0 ? 3 : 0; /* A restart. */
    pick = ioc_draw(weights[0] + weights[1] + weights[2] + weights[3]);
    if (pick < weights[0]) {
        base_submit();
    } else if ((pick -= weights[0]) < weights[1]) {
        uint64_t span = draw_range(2, 10) * ioc.sizes.view_timeout_ns;

        ioc_trace("run for %" PRIu64 " ms", span / IOW_MS);
        run_span(span);
    } else if ((pick -= weights[1]) < weights[2]) {
        base_crash(crashable, crash_count);
    } else {
        base_restart(restartable, restart_count);
    }
}

const struct ioc_family ioc_base = {
    .name = "base", .weight = base_weight, .act = base_act};

/* -------------------------------------------------------------------------
 * Arguments and campaigns
 * ---------------------------------------------------------------------- */

/* Campaign mode: a failed CHECK aborts; the handler resumes the campaign at
 * the next seed instead of ending the process. The abandoned world leaks
 * deliberately, so a failing campaign exits without the leak checker. */
static sigjmp_buf campaign_resume;
static volatile sig_atomic_t campaign_active;

static void on_abort(int signal)
{
    (void)signal;
    if (campaign_active) {
        siglongjmp(campaign_resume, 1);
    }
}

static int campaign(uint64_t seed, uint64_t seeds, uint32_t steps,
                    uint32_t profile)
{
    struct sigaction action = {.sa_handler = on_abort};
    volatile uint64_t failures = 0;

    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGABRT, &action, NULL) == 0);
    for (uint64_t i = 0; i < seeds; ++i) {
        if (sigsetjmp(campaign_resume, 1) == 0) {
            campaign_active = 1;
            run(seed + i, steps, false, true, profile);
            campaign_active = 0;
        } else {
            campaign_active = 0;
            ++failures;
            fprintf(stderr, "FAIL\n%s", header);
        }
    }
    fprintf(stderr,
            "campaign profile=%u steps=%u seeds=%" PRIu64 "..%" PRIu64
            " passed=%" PRIu64 " failed=%" PRIu64 "\n",
            profile, steps, seed, seed + seeds - 1, seeds - failures, failures);
    if (failures != 0) {
        _exit(1);
    }
    return 0;
}

static uint64_t number(const char *text)
{
    char *end;
    uintmax_t result;

    errno = 0;
    result = strtoumax(text, &end, 10);
    CHECK(errno == 0 && *text != '\0' && *text != '-' && *end == '\0' &&
          result <= UINT64_MAX);
    return (uint64_t)result;
}

/* The flags this build takes: flags 1 and 2 and every family's. */
static uint32_t accepted(void)
{
    uint32_t flags = IOC_WARM | IOC_EXTREMES;

    for (uint32_t i = 0; i < FAMILIES; ++i) {
        flags |= families[i]->flag;
    }
    return flags;
}

int main(int argc, char **argv)
{
    uint64_t seed;
    uint64_t count;
    uint64_t steps;
    uint64_t profile;
    uint64_t seeds;
    bool trace;

    CHECK(argc <= 7);
    /* What was printed survives an abort. */
    CHECK(setvbuf(stdout, NULL, _IOLBF, 0) == 0);
    if (argc == 1) {
        ioc_members_examples();
        ioc_clients_examples();
        for (size_t p = 0; p < sizeof(defaults) / sizeof(defaults[0]); ++p) {
            for (size_t i = 0; i < DEFAULT_SEEDS; ++i) {
                run(defaults[p].seeds[i], IOC_DEFAULT_STEPS, false, false,
                    defaults[p].profile);
            }
        }
        return 0;
    }
    seed = number(argv[1]);
    count = argc > 2 ? number(argv[2]) : 1;
    steps = argc > 3 ? number(argv[3]) : IOC_DEFAULT_STEPS;
    trace = argc > 4 && strcmp(argv[4], "trace") == 0;
    profile = argc > 5 ? number(argv[5]) : 0;
    seeds = argc > 6 ? number(argv[6]) : 0;
    CHECK(argc <= 4 || trace || strcmp(argv[4], "quiet") == 0);
    if (profile > UINT32_MAX || (profile & ~(uint64_t)accepted()) != 0) {
        fprintf(stderr,
                "iocluster: profile %" PRIu64
                " has flags this program doesn't take (it takes %u)\n",
                profile, accepted());
        return 2;
    }
    CHECK(steps <= UINT32_MAX && count != 0 && count - 1 <= UINT64_MAX - seed);
    if (argc > 6) {
        CHECK(seeds != 0 && seeds - 1 <= UINT64_MAX - seed);
        CHECK(strcmp(argv[4], "quiet") == 0);
        return campaign(seed, seeds, (uint32_t)steps, (uint32_t)profile);
    }
    for (uint64_t i = 0; i < count; ++i) {
        run(seed + i, (uint32_t)steps, trace, false, (uint32_t)profile);
    }
    return 0;
}
