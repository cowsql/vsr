#include "config.h"

#include "fuzzy/iocluster.h"

#include "io/engine.h"
#include "lib/check.h"
#include "lib/kv_application.h"
#include "lib/linearize.h"
#include "vsr-client.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The seeded I/O scheduler's client programs (docs/design/iocluster.md
 * "Clients", "Actions" and "Oracles", flag 256). Each program is one
 * vsr-client.h arena with a few lanes. It sends the commands of
 * tests/lib/kv_application.c to the group and reads through linearizable and
 * causal barriers, over a transport that loses and doubles what it carries,
 * and it crashes with and without its saved state. A program learns of the
 * group only what the library and the replies tell it, through membership
 * changes too (flag 32); it is told the membership, as a deployment's
 * discovery would, only once its library holds no member of the group any
 * more.
 *
 * What the programs observe is checked apart from the library: I8 (no lane
 * fails), I9 (a read shows the history's value) and I10 (every key is
 * linearizable). The model of the last two is kv's own apply, on a map that
 * holds only the key. The base's clients send their commands to the same
 * replicas, and the model leaves them out, since they never change the map:
 * the text kv reads of one ends at the first zero byte of its 8-byte number,
 * and the shortest command that changes the map has five bytes, so it would
 * take a number of 2^32.
 */

#define PROGRAMS 3u
#define LANES 2u
#define KEYS 6u
#define OPERATIONS IOW_HISTORY /* Requests of a run, and reads. */
#define IMAGE_BYTES 512u
#define QUEUE 256u
#define READ_WAIT 32u /* A read's longest wait, in view timeouts. */

_Static_assert(PROGRAMS *LANES + PROGRAMS + IOC_ABANDONED <= IOC_OPEN_MAX,
               "the bound on open operations holds every one");
_Static_assert(IOC_OPEN_MAX <= LIN_WINDOW, "the checker's window holds them");
_Static_assert(IOW_RESULT_MAX <= LIN_TEXT, "a result fits the checker's text");

/* A request of a lane, from its begin on: what is checked, and the body that
 * the library borrows. A crash leaves it: it is also the saved body. */
struct request {
    struct lin_op lin; /* `returned` is LIN_NEVER until a DONE. */
    uint64_t op;       /* The DONE's. */
    struct vsr_span span;
    struct vsr_blob body;
};

enum read_state {
    READ_OPEN,
    READ_ANSWERED, /* READY, and not yet fed to the library. */
    READ_OBSERVED,
    READ_DROPPED
};

struct read {
    struct lin_op lin; /* A `get`; `returned` is LIN_NEVER until READY. */
    uint32_t state;    /* enum read_state */
    uint32_t program;
    uint32_t consistency;
    uint32_t member;
    uint32_t incarnation; /* Of the member's node. */
    uint64_t cookie;
    uint64_t min_op;
    uint64_t applied;
    uint64_t view;
    uint64_t give_up_ns;
};

/* A client incarnation: iow_client(IOC_CLIENTS + 1 + its index). */
struct incarnation {
    uint32_t program;
    uint32_t lane;
    uint64_t last; /* The number it began last. */
    bool queried;
    uint32_t request[OPERATIONS]; /* By number: an index of `requests`. */
};

struct lane {
    uint32_t handle;   /* The library's. */
    uint32_t identity; /* Index of `incarnations`. */
    bool resume;       /* DETACHED after a query that settled nothing. */
    uint32_t quota;    /* Requests the end phase still has it begin. */
    /* While QUERYING: the query's member and route, and its end. */
    uint32_t query_member;
    uint64_t query_route; /* 0: it was lost. */
    uint64_t query_deadline_ns;
};

struct program {
    void *arena;
    struct vsr_client *client;
    unsigned char image[IMAGE_BYTES]; /* The saved state. */
    size_t image_size;
    struct lane lanes[LANES];
    struct read *read; /* The one it has open or answered; NULL: none. */
    /* The first route, at each member, of what this process sent: a reply to
     * an earlier one is to a process that is gone. */
    uint64_t first_route[IOW_NODES];
};

/* A reply that the hook saw, copied, with its membership and result. */
struct arrival {
    uint32_t identity;
    uint32_t member;
    uint64_t route;
    uint64_t at_ns;
    struct vsr_reply reply;
    struct vsr_membership membership;
    struct vsr_member members[IOW_MEMBERS];
    char text[LIN_TEXT];
};

static struct {
    uint32_t programs; /* P */
    uint32_t lanes;    /* L */
    uint32_t keys;     /* K */
    uint64_t timeout_ns;
} drawn;

static struct program programs[PROGRAMS];
static struct incarnation incarnations[IOC_INCARNATIONS];
static uint32_t incarnations_count;
static struct request requests[OPERATIONS];
static uint32_t requests_count;
static struct read reads[OPERATIONS];
static uint32_t reads_count;
static struct arrival arrivals[QUEUE];
static uint32_t arrivals_count;

/* In [low, high]. */
static uint32_t draw_range(uint32_t low, uint32_t high)
{
    CHECK(low <= high);
    return low + ioc_draw(high - low + 1);
}

static uint32_t index_of(const struct program *p)
{
    return (uint32_t)(p - programs);
}

static uint64_t client_of(const struct lane *lane)
{
    return IOC_CLIENTS + 1 + lane->identity;
}

static struct vsr_client_lane_status status_of(const struct program *p,
                                               const struct lane *lane)
{
    struct vsr_client_lane_status status;

    vsr_client_lane_status(p->client, lane->handle, &status);
    return status;
}

/* The request a lane has pending, or NULL. */
static struct request *pending(const struct program *p, const struct lane *lane)
{
    const uint64_t number = status_of(p, lane).pending_number;
    const struct incarnation *i = &incarnations[lane->identity];

    if (number == 0) {
        return NULL;
    }
    CHECK(number == i->last);
    return &requests[i->request[number]];
}

/* -------------------------------------------------------------------------
 * The model: kv's own apply, on one key
 * ---------------------------------------------------------------------- */

static void model(void *ctx, const struct lin_value *before,
                  const char *command, struct lin_value *after,
                  char result[LIN_TEXT], int32_t *code)
{
    struct kv kv;
    struct vsr_span span = {command, strlen(command)};
    struct vsr_blob body = {&span, span.size, 1, 0};
    struct vsr_entry entry;
    const char *key = strchr(command, ' ');
    const char *value;
    char name[KV_KEY_BYTES];
    size_t length = 0;

    (void)ctx;
    CHECK(key != NULL);
    key++;
    CHECK(strcspn(key, " ") < sizeof(name));
    snprintf(name, sizeof(name), "%.*s", (int)strcspn(key, " "), key);
    memset(&kv, 0, sizeof(kv));
    if (before->present) {
        CHECK(strlen(before->text) < KV_VALUE_BYTES);
        kv.count = 1;
        memcpy(kv.entries[0].key, name, sizeof(name));
        memcpy(kv.entries[0].value, before->text, KV_VALUE_BYTES);
    }
    memset(&entry, 0, sizeof(entry));
    entry.type = VSR_REQUEST_COMMAND;
    entry.body = &body;
    *code = kv_application.apply(&kv, &entry, result, LIN_TEXT, &length);
    CHECK(length < LIN_TEXT);
    value = kv_get(&kv, name);
    after->present = value != NULL;
    if (value != NULL) {
        snprintf(after->text, sizeof(after->text), "%s", value);
    }
}

/* The model as a function of its own: it wants its outputs zeroed. */
static struct lin_value step_model(const struct lin_value *before,
                                   const char *command, char result[LIN_TEXT],
                                   int32_t *code)
{
    struct lin_value after;

    memset(&after, 0, sizeof(after));
    memset(result, 0, LIN_TEXT);
    *code = 0;
    model(NULL, before, command, &after, result, code);
    return after;
}

/* A key's value at `applied`, from the history's library requests alone, each
 * with the body its program began. The base's and the administrator's entries
 * never change the map. */
static struct lin_value value_at(uint32_t key, uint64_t applied)
{
    const struct iow_history *h = ioc_history();
    struct lin_value value = {0};

    CHECK(applied == 0 || h != NULL);
    CHECK(applied < IOW_HISTORY);
    for (uint64_t op = 1; op <= applied; ++op) {
        const struct incarnation *i;
        const struct request *r;
        char result[LIN_TEXT];
        int32_t code;

        CHECK(h->known[op]);
        if (h->client[op] <= IOC_CLIENTS || h->client[op] == IOC_ADMIN) {
            continue; /* A control entry, or the base's (above). */
        }
        CHECK(h->client[op] <= IOC_CLIENTS + incarnations_count);
        i = &incarnations[h->client[op] - IOC_CLIENTS - 1];
        CHECK(h->number[op] >= 1 && h->number[op] <= i->last);
        r = &requests[i->request[h->number[op]]];
        if (r->lin.key == key) {
            value = step_model(&value, r->lin.command, result, &code);
        }
    }
    return value;
}

/* -------------------------------------------------------------------------
 * Programs
 * ---------------------------------------------------------------------- */

static void save(struct program *p)
{
    CHECK(vsr_client_export(p->client, p->image, sizeof(p->image),
                            &p->image_size) == VSR_OK);
}

/* A new process: an empty arena, with room for the largest group, that knows
 * the membership `seed`, or none when NULL. */
static void boot(struct program *p, const struct vsr_membership *seed)
{
    struct vsr_client_options options;
    struct vsr_layout layout;

    memset(&options, 0, sizeof(options));
    options.seed = seed;
    options.lanes = drawn.lanes;
    options.members = IOW_MEMBERS;
    options.request_timeout_ns = drawn.timeout_ns;
    options.backoff_ns = ioc.sizes.retry_ns;
    options.backoff_max_ns = 8 * ioc.sizes.view_timeout_ns;
    CHECK(vsr_client_layout(&options, &layout) == VSR_OK);
    /* Its own block each time, so that nothing of an arena that a crash took
     * is read again. */
    p->arena = aligned_alloc(layout.alignment, layout.size);
    CHECK(p->arena != NULL);
    CHECK(vsr_client_init(p->arena, layout.size, &options, &p->client) ==
          VSR_OK);
}

static void open_lanes(struct program *p)
{
    memset(p->lanes, 0, sizeof(p->lanes));
    for (uint32_t i = 0; i < drawn.lanes; ++i) {
        struct lane *lane = &p->lanes[i];
        struct incarnation *identity;

        CHECK(incarnations_count < IOC_INCARNATIONS);
        lane->identity = incarnations_count++;
        identity = &incarnations[lane->identity];
        identity->program = index_of(p);
        identity->lane = i;
        identity->last = 0;
        identity->queried = false;
        CHECK(vsr_client_open(p->client, iow_client(client_of(lane)), 1,
                              &lane->handle) == VSR_OK);
    }
    save(p);
}

/* A process with no saved state: it knows the group as it is now. */
static void boot_afresh(struct program *p)
{
    const struct vsr_membership seed = ioc_membership(&ioc.known);

    boot(p, &seed);
    open_lanes(p);
}

/* Gives a program the known membership if its library holds no member of it:
 * nobody is left that it could ask. With one left it gets no help, and must
 * follow the group by the replies alone. */
static void discover(struct program *p)
{
    const struct vsr_membership known = ioc_membership(&ioc.known);
    struct vsr_client_status status;

    vsr_client_get_status(p->client, &status);
    CHECK(status.membership != NULL);
    for (uint32_t i = 0; i < status.membership->count; ++i) {
        if (ioc_names(&ioc.known, status.membership->members[i].id)) {
            return;
        }
    }
    ioc_trace("program %u holds no member of the group, learns epoch %" PRIu64
              " after %" PRIu64,
              index_of(p) + 1, known.epoch, status.epoch);
    CHECK(vsr_client_learn(p->client, &known, VSR_NO_REPLICA) == VSR_OK);
    ioc.library.learned++;
}

static void clients_configure(void)
{
    for (uint32_t i = 0; i < PROGRAMS; ++i) {
        free(programs[i].arena); /* A campaign's failed seed left it. */
    }
    memset(programs, 0, sizeof(programs));
    memset(&drawn, 0, sizeof(drawn));
    incarnations_count = requests_count = reads_count = arrivals_count = 0;
    drawn.programs = draw_range(1, PROGRAMS);
    drawn.lanes = draw_range(1, LANES);
    drawn.keys = draw_range(2, KEYS);
    drawn.timeout_ns = draw_range(1, 4) * ioc.sizes.view_timeout_ns;
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        boot_afresh(&programs[i]);
    }
    ioc_header(
        "  library: programs %u lanes %u keys %u request_timeout %" PRIu64
        " ms open_max %u incarnations %u abandoned_max %u",
        drawn.programs, drawn.lanes, drawn.keys, drawn.timeout_ns / IOW_MS,
        IOC_OPEN_MAX, IOC_INCARNATIONS, IOC_ABANDONED);
}

/* The operations open in the history: each request with no response, the
 * abandoned ones among them, and each read that waits. */
static uint32_t open_operations(void)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < requests_count; ++i) {
        count += requests[i].lin.returned == LIN_NEVER ? 1u : 0u;
    }
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        const struct read *read = programs[i].read;

        count += read != NULL && read->state == READ_OPEN ? 1u : 0u;
    }
    return count;
}

/* -------------------------------------------------------------------------
 * The transport
 * ---------------------------------------------------------------------- */

/* Whether a member takes what a program sends it. One that is down doesn't,
 * nor one whose engine has left a quarter of its queue's requests waiting: it
 * sheds load, as a server would. Beyond that its caller's one queue could hold
 * a completion behind a request that waits for it
 * (open/run-loop-completion-behind-requests); the rest of the queue is the
 * base's, whose clients wait twice as long at each resend, and a lane's
 * don't. */
static bool takes(uint32_t member)
{
    const struct iow_app *app = ioc.member[member].app;

    return ioc_up(member) &&
           app->node->pending_count + app->replica->events_count <
               ioc.sizes.io_limits.events / 4;
}

/* The node to send to for a replica the library names, which is always one of
 * the membership it holds. False when that node no longer holds the replica,
 * or takes nothing: what is sent is then lost. */
static bool reaches(const struct program *p, uint64_t replica, uint32_t *member)
{
    struct vsr_client_status status;
    bool held = false;

    vsr_client_get_status(p->client, &status);
    CHECK(status.membership != NULL);
    for (uint32_t i = 0; i < status.membership->count; ++i) {
        held = held || status.membership->members[i].id == replica;
    }
    CHECK(held);
    *member = ioc_index(replica);
    return ioc_holds(replica) && takes(*member);
}

/* A drawn member that is up, other than `except`. */
static bool draw_up(uint32_t except, uint32_t *member)
{
    uint32_t up[IOW_NODES];
    uint32_t count = 0;

    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        if (i != except && ioc_up(i)) {
            up[count++] = i;
        }
    }
    if (count == 0) {
        return false;
    }
    *member = up[ioc_draw(count)];
    return true;
}

/* One in 16, and none once the end phase has begun. */
static bool misfortune(void)
{
    return !ioc.ending && ioc_draw(16) == 0;
}

static void transmit(struct program *p, const struct lane *lane,
                     const struct vsr_client_attempt *attempt)
{
    const uint64_t number = attempt->request.id.number;
    uint32_t member = 0;
    uint32_t other;
    bool known = true;
    bool reached;

    CHECK(attempt->request.id.client.lo == client_of(lane));
    if (attempt->replica == VSR_NO_REPLICA) {
        known = draw_up(UINT32_MAX, &member);
        reached = known && takes(member);
    } else {
        reached = reaches(p, attempt->replica, &member);
    }
    if (!reached || misfortune()) {
        ioc_trace("program %u lane %u request %" PRIu64 " attempt %u lost",
                  index_of(p) + 1, lane->handle + 1, number, attempt->attempt);
    } else {
        (void)iow_submit_request(ioc.member[member].app, &attempt->request);
        ioc_trace("program %u lane %u request %" PRIu64
                  " attempt %u to member %u",
                  index_of(p) + 1, lane->handle + 1, number, attempt->attempt,
                  member + 1);
    }
    if (known && misfortune() && draw_up(member, &other) && takes(other)) {
        (void)iow_submit_request(ioc.member[other].app, &attempt->request);
        ioc_trace("program %u lane %u request %" PRIu64
                  " attempt %u also to member %u",
                  index_of(p) + 1, lane->handle + 1, number, attempt->attempt,
                  other + 1);
    }
}

/* I8: a reply to a request or a query of this incarnation has a status that
 * vsr-api.md allows it. One epoch, without flag 32, rules out NEW_EPOCH, one
 * body per number INVALID, and a store with room for every incarnation LIMIT.
 * I11 has checked the membership that came with it. */
static void check_status(const struct incarnation *i,
                         const struct vsr_reply *reply)
{
    static const char *const names[] = {
        "OK",    "NOT_PRIMARY",   "NEW_EPOCH",      "BUSY",         "INVALID",
        "LIMIT", "STALE_REQUEST", "CLIENT_UNKNOWN", "CLIENT_STATE", "TIMEOUT"};
    const uint64_t number = reply->request.number;

    switch (reply->status) {
    case VSR_REPLY_OK:
        if ((reply->flags & VSR_REPLY_EXECUTED) != 0 && number >= 1 &&
            number <= i->last) {
            return;
        }
        break;
    case VSR_REPLY_NOT_PRIMARY:
    case VSR_REPLY_BUSY:
        return;
    case VSR_REPLY_NEW_EPOCH:
        if ((ioc.profile & IOC_MEMBERSHIP) != 0) {
            return;
        }
        break;
    case VSR_REPLY_STALE_REQUEST:
        /* A late answer to an earlier number of its lane. */
        if (number < i->last) {
            return;
        }
        break;
    case VSR_REPLY_CLIENT_UNKNOWN:
        if (i->queried) {
            return;
        }
        break;
    case VSR_REPLY_CLIENT_STATE:
        if (i->queried && number >= 1 && number <= i->last) {
            return;
        }
        break;
    default:
        break;
    }
    fprintf(stderr,
            "I8: program %u lane %u: request %" PRIu64 "/%" PRIu64
            " of %" PRIu64 " begun answered with status %u (%s), which "
            "vsr-api.md rules out\n",
            i->program + 1, i->lane + 1, reply->request.client.lo, number,
            i->last, reply->status,
            reply->status < sizeof(names) / sizeof(names[0])
                ? names[reply->status]
                : "unknown");
    CHECK(false);
}

static struct read *read_of(const struct iow_app *app, uint64_t cookie)
{
    for (uint32_t i = reads_count; i > 0; --i) {
        struct read *read = &reads[i - 1];

        if (ioc.member[read->member].app == app && read->cookie == cookie) {
            CHECK(read->incarnation == app->node->incarnation);
            return read;
        }
    }
    return NULL;
}

/* Read refusals carry no client; the programs' reads are the only ones. */
static void refused(const struct iow_app *app, uint64_t route,
                    const struct vsr_reply *reply)
{
    struct read *read = read_of(app, route);

    CHECK(read != NULL);
    if (reply->status != VSR_REPLY_NOT_PRIMARY &&
        reply->status != VSR_REPLY_BUSY &&
        reply->status != VSR_REPLY_NEW_EPOCH &&
        reply->status != VSR_REPLY_TIMEOUT) {
        fprintf(stderr,
                "I8: program %u: read refused with status %u, which "
                "protocol.md rules out\n",
                read->program + 1, reply->status);
        CHECK(false);
    }
    CHECK(read->state == READ_OPEN || read->state == READ_DROPPED);
    if (read->state == READ_OPEN) {
        read->state = READ_DROPPED;
        if (reply->status == VSR_REPLY_NEW_EPOCH) {
            ioc.library.new_epoch_reads++;
        }
        ioc_trace("program %u read refused with status %u", read->program + 1,
                  reply->status);
    }
}

static bool clients_reply(struct iow_app *app, uint64_t route,
                          const struct vsr_reply *reply)
{
    const struct vsr_id client = reply->request.client;
    const struct vsr_blob *data = &reply->result.data;
    const uint32_t member = app->node->index;
    const struct incarnation *i;
    const struct program *p;
    struct arrival *a;
    size_t filled = 0;

    if (client.hi == 0 && client.lo == 0) {
        refused(app, route, reply);
        return true;
    }
    if (client.hi != iow_client(1).hi || client.lo <= IOC_CLIENTS) {
        return false;
    }
    CHECK(client.lo <= IOC_CLIENTS + incarnations_count);
    i = &incarnations[client.lo - IOC_CLIENTS - 1];
    check_status(i, reply);
    p = &programs[i->program];
    if (route < p->first_route[member]) {
        return true; /* To a process that is gone. */
    }
    CHECK(client_of(&p->lanes[i->lane]) == client.lo);
    CHECK(arrivals_count < QUEUE);
    a = &arrivals[arrivals_count++];
    memset(a, 0, sizeof(*a));
    a->identity = (uint32_t)(client.lo - IOC_CLIENTS - 1);
    a->member = member;
    a->route = route;
    a->at_ns = iow_now();
    a->reply = *reply;
    if (reply->membership != NULL) {
        a->membership = *reply->membership;
        CHECK(a->membership.count <= IOW_MEMBERS);
        memcpy(a->members, reply->membership->members,
               a->membership.count * sizeof(a->members[0]));
    }
    CHECK(data->size < LIN_TEXT);
    for (uint32_t s = 0; s < data->count; ++s) {
        memcpy(a->text + filled, data->spans[s].data, data->spans[s].size);
        filled += data->spans[s].size;
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Requests
 * ---------------------------------------------------------------------- */

static void begin(struct program *p, struct lane *lane)
{
    struct incarnation *identity = &incarnations[lane->identity];
    const uint64_t number = status_of(p, lane).next_number;
    const uint32_t key = ioc_draw(drawn.keys);
    const uint32_t kind = ioc_draw(8);
    struct vsr_client_attempt attempt;
    struct request *r;

    CHECK(open_operations() < IOC_OPEN_MAX);
    CHECK(requests_count < OPERATIONS && number == identity->last + 1);
    r = &requests[requests_count];
    memset(r, 0, sizeof(*r));
    r->lin.key = key;
    r->lin.invoked = iow_now();
    r->lin.returned = LIN_NEVER;
    if (kind < 4) { /* Every value set is unique. */
        snprintf(r->lin.command, sizeof(r->lin.command),
                 "set k%u v%" PRIu64 ".%" PRIu64, key, client_of(lane), number);
    } else {
        snprintf(r->lin.command, sizeof(r->lin.command), "%s k%u",
                 kind < 6   ? "incr"
                 : kind < 7 ? "del"
                            : "get",
                 key);
    }
    r->span.data = r->lin.command;
    r->span.size = strlen(r->lin.command);
    r->body.spans = &r->span;
    r->body.size = r->span.size;
    r->body.count = 1;
    CHECK(vsr_client_begin(p->client, lane->handle, VSR_REQUEST_COMMAND,
                           &r->body, iow_now(), &attempt) == VSR_OK);
    identity->request[number] = requests_count++;
    identity->last = number;
    save(p);
    ioc_trace("program %u lane %u begins request %" PRIu64 ": %s",
              index_of(p) + 1, lane->handle + 1, number, r->lin.command);
    transmit(p, lane, &attempt);
}

/* I8: a DONE names the op that holds the lane's request, and a second one, from
 * a resume after a DONE that was not saved, says the same again. */
static void done(struct program *p, struct lane *lane, const struct arrival *a)
{
    const struct vsr_reply *reply = &a->reply;
    const struct incarnation *identity = &incarnations[lane->identity];
    const struct iow_history *h = ioc_history();
    const uint64_t number = reply->request.number;
    struct request *r = &requests[identity->request[number]];

    CHECK(number == identity->last);
    if (h == NULL || reply->op >= IOW_HISTORY || !h->known[reply->op] ||
        h->client[reply->op] != client_of(lane) ||
        h->number[reply->op] != number) {
        fprintf(stderr,
                "I8: program %u lane %u: request %" PRIu64 "/%" PRIu64
                " done at op %" PRIu64 ", which doesn't hold it\n",
                index_of(p) + 1, lane->handle + 1, client_of(lane), number,
                reply->op);
        CHECK(false);
    }
    if (r->lin.returned == LIN_NEVER) {
        r->lin.returned = a->at_ns;
        /* A query's CLIENT_STATE may carry no result; a kv result has text. */
        r->lin.known =
            reply->status == VSR_REPLY_OK || reply->result.data.size > 0;
        r->lin.code = reply->result.code;
        memcpy(r->lin.result, a->text, sizeof(r->lin.result));
        r->op = reply->op;
        ioc.library.answers++;
    } else if (r->op != reply->op ||
               (r->lin.known && (r->lin.code != reply->result.code ||
                                 strcmp(r->lin.result, a->text) != 0))) {
        fprintf(stderr,
                "I8: program %u lane %u: request %" PRIu64 "/%" PRIu64
                " done at op %" PRIu64 " with code %d '%s', and before at op "
                "%" PRIu64 " with code %d '%s'\n",
                index_of(p) + 1, lane->handle + 1, client_of(lane), number,
                reply->op, reply->result.code, a->text, r->op, r->lin.code,
                r->lin.result);
        CHECK(false);
    }
    ioc_trace("program %u lane %u done with request %" PRIu64 " at op %" PRIu64
              ": %s",
              index_of(p) + 1, lane->handle + 1, number, reply->op, a->text);
    if (ioc.ending || ioc_draw(2) == 0) {
        save(p);
    }
}

static void act_on(struct program *p, struct lane *lane,
                   const struct vsr_client_outcome *outcome,
                   const struct arrival *a)
{
    switch (outcome->action) {
    case VSR_CLIENT_DONE:
        done(p, lane, a);
        return;
    case VSR_CLIENT_RETRY:
        transmit(p, lane, &outcome->attempt);
        return;
    case VSR_CLIENT_WAIT:
    case VSR_CLIENT_IGNORE:
        return;
    default:
        break;
    }
    fprintf(stderr,
            "I8: program %u lane %u: request %" PRIu64 "/%" PRIu64
            " ended with action %u status %u\n",
            index_of(p) + 1, lane->handle + 1, client_of(lane),
            incarnations[lane->identity].last, outcome->action,
            outcome->status);
    CHECK(false);
}

static void feed(struct arrival *a)
{
    const struct incarnation *i = &incarnations[a->identity];
    struct program *p = &programs[i->program];
    struct lane *lane = &p->lanes[i->lane];
    struct vsr_client_outcome outcome;
    struct vsr_span span = {a->text, a->reply.result.data.size};

    if (misfortune()) {
        ioc_trace("program %u lane %u loses a reply", i->program + 1,
                  i->lane + 1);
        return;
    }
    if (a->reply.membership != NULL) {
        a->membership.members = a->members;
        a->reply.membership = &a->membership;
    }
    a->reply.result.data.spans = span.size > 0 ? &span : NULL;
    a->reply.result.data.count = span.size > 0 ? 1 : 0;
    if (status_of(p, lane).state == VSR_CLIENT_LANE_QUERYING &&
        lane->query_route == a->route && lane->query_member == a->member) {
        CHECK(vsr_client_queried(p->client, lane->handle, &a->reply, iow_now(),
                                 &outcome) == VSR_OK);
        if (a->reply.status == VSR_REPLY_NEW_EPOCH) {
            ioc.library.new_epoch_queries++;
        }
        /* A query that settles nothing leads to a resume. */
        lane->resume = outcome.action == VSR_CLIENT_IGNORE;
        ioc_trace("program %u lane %u query answered with status %u",
                  i->program + 1, i->lane + 1, a->reply.status);
    } else {
        CHECK(vsr_client_reply(p->client, lane->handle, &a->reply, iow_now(),
                               &outcome) == VSR_OK);
        if (a->reply.status == VSR_REPLY_NEW_EPOCH &&
            outcome.action != VSR_CLIENT_IGNORE) {
            ioc.library.new_epoch_lanes++;
            ioc_trace("program %u lane %u takes NEW_EPOCH of epoch %" PRIu64,
                      i->program + 1, i->lane + 1, a->membership.epoch);
        }
    }
    act_on(p, lane, &outcome, a);
}

static void resume(struct program *p, struct lane *lane)
{
    const struct request *r = pending(p, lane);
    struct vsr_client_attempt attempt;

    CHECK(r != NULL);
    CHECK(vsr_client_resume(p->client, lane->handle, &r->body, iow_now(),
                            &attempt) == VSR_OK);
    lane->resume = false;
    ioc_trace("program %u lane %u resumes", index_of(p) + 1, lane->handle + 1);
    transmit(p, lane, &attempt);
}

static void query(struct program *p, struct lane *lane)
{
    struct vsr_id client;
    uint64_t replica = VSR_NO_REPLICA;
    uint32_t member = 0;
    bool sent;

    CHECK(vsr_client_query(p->client, lane->handle, &client, &replica) ==
          VSR_OK);
    CHECK(client.lo == client_of(lane));
    if (replica != VSR_NO_REPLICA) {
        sent = reaches(p, replica, &member);
    } else {
        sent = draw_up(UINT32_MAX, &member) && takes(member);
    }
    sent = sent && !misfortune();
    incarnations[lane->identity].queried = true;
    lane->query_member = member;
    lane->query_route =
        sent ? iow_client_query(ioc.member[member].app, client) : 0;
    lane->query_deadline_ns = iow_now() + drawn.timeout_ns;
    ioc_trace("program %u lane %u query %s %" PRIu64, index_of(p) + 1,
              lane->handle + 1, sent ? "to member" : "lost, for member",
              replica);
}

/* -------------------------------------------------------------------------
 * Reads
 * ---------------------------------------------------------------------- */

static void begin_read(struct program *p)
{
    const uint32_t key = ioc_draw(drawn.keys);
    uint32_t consistency =
        ioc_draw(2) == 0 ? VSR_READ_LINEARIZABLE : VSR_READ_CAUSAL;
    const uint64_t deadline =
        iow_now() + (uint64_t)draw_range(1, 8) * ioc.sizes.view_timeout_ns;
    struct vsr_read_barrier barrier;
    uint64_t replica = VSR_NO_REPLICA;
    uint32_t member;
    struct read *read;

    CHECK(vsr_client_read(p->client, consistency, deadline, &barrier,
                          &replica) == VSR_OK);
    if (replica == VSR_NO_REPLICA) { /* Linearizable, with no known primary. */
        consistency = VSR_READ_CAUSAL;
        CHECK(vsr_client_read(p->client, consistency, deadline, &barrier,
                              &replica) == VSR_OK);
    }
    if (!reaches(p, replica, &member)) {
        ioc_trace("program %u read of k%u at member %" PRIu64 " lost",
                  index_of(p) + 1, key, replica);
        return;
    }
    CHECK(open_operations() < IOC_OPEN_MAX && reads_count < OPERATIONS);
    read = &reads[reads_count++];
    memset(read, 0, sizeof(*read));
    read->lin.key = key;
    read->lin.invoked = iow_now();
    read->lin.returned = LIN_NEVER;
    snprintf(read->lin.command, sizeof(read->lin.command), "get k%u", key);
    read->program = index_of(p);
    read->consistency = consistency;
    read->member = member;
    read->incarnation = ioc.member[read->member].app->node->incarnation;
    read->min_op = barrier.min_op;
    read->give_up_ns = iow_now() + READ_WAIT * ioc.sizes.view_timeout_ns;
    read->cookie = iow_read_barrier(ioc.member[read->member].app, &barrier);
    p->read = read;
    ioc_trace("program %u %s read of k%u at member %" PRIu64
              ", min_op %" PRIu64,
              read->program + 1,
              consistency == VSR_READ_CAUSAL ? "causal" : "linearizable", key,
              replica, read->min_op);
}

/* I9, for every READ_READY, one of a read that its program dropped too. */
static void clients_read_ready(struct iow_app *app,
                               const struct vsr_read_fence *fence)
{
    struct read *read = read_of(app, fence->cookie);
    struct lin_value value = {0};
    struct lin_value expected;
    const char *found;
    char name[KV_KEY_BYTES];

    CHECK(read != NULL);
    CHECK(read->state == READ_OPEN || read->state == READ_DROPPED);
    snprintf(name, sizeof(name), "k%u", read->lin.key);
    found = kv_get(app->state, name);
    value.present = found != NULL;
    snprintf(value.text, sizeof(value.text), "%s", found == NULL ? "" : found);
    expected = value_at(read->lin.key, fence->applied);
    if (fence->applied < read->min_op || value.present != expected.present ||
        strcmp(value.text, expected.text) != 0) {
        fprintf(stderr,
                "I9: program %u read of %s at member %u: op %" PRIu64
                " of at least %" PRIu64 " holds %s'%s', the history %s'%s'\n",
                read->program + 1, name, read->member + 1, fence->applied,
                read->min_op, value.present ? "" : "nothing ", value.text,
                expected.present ? "" : "nothing ", expected.text);
        CHECK(false);
    }
    if (read->state == READ_DROPPED) {
        return;
    }
    read->state = READ_ANSWERED;
    read->applied = fence->applied;
    read->view = fence->view;
    read->lin.returned = iow_now();
    read->lin.known = true;
    /* What a `get` of this value answers. */
    (void)step_model(&value, read->lin.command, read->lin.result,
                     &read->lin.code);
}

static void drive_read(struct program *p)
{
    struct read *read = p->read;
    const struct iow_app *app;

    if (read == NULL) {
        return;
    }
    app = ioc.member[read->member].app;
    if (read->state == READ_ANSWERED) {
        read->state = READ_OBSERVED;
        (void)vsr_client_observe(p->client, read->view, read->applied);
        if (read->consistency == VSR_READ_LINEARIZABLE) {
            ioc.library.linearizable++;
        } else {
            ioc.library.causal++;
        }
        ioc_trace("program %u read k%u at op %" PRIu64 ": %s", index_of(p) + 1,
                  read->lin.key, read->applied, read->lin.result);
    } else if (read->state == READ_OPEN &&
               (!ioc_up(read->member) ||
                app->node->incarnation != read->incarnation ||
                iow_now() >= read->give_up_ns)) {
        read->state = READ_DROPPED;
        ioc_trace("program %u gives its read up", index_of(p) + 1);
    }
    if (read->state != READ_OPEN) {
        p->read = NULL;
    }
}

/* -------------------------------------------------------------------------
 * Crashes
 * ---------------------------------------------------------------------- */

/* The process is gone, and with it its arena, its read and every reply that
 * reached it or still comes to what it sent. */
static void end_process(struct program *p)
{
    uint32_t kept = 0;

    free(p->arena);
    p->arena = NULL;
    p->client = NULL;
    if (p->read != NULL) {
        p->read->state = READ_DROPPED;
        p->read = NULL;
    }
    for (uint32_t i = 0; i < arrivals_count; ++i) {
        if (incarnations[arrivals[i].identity].program != index_of(p)) {
            arrivals[kept++] = arrivals[i];
        }
    }
    arrivals_count = kept;
    for (uint32_t i = 0; i < ioc.nodes; ++i) {
        p->first_route[i] = ioc.member[i].app->next_route;
    }
}

/* The membership it knows is its image's: a later seed would win over it, and
 * be a help that the process doesn't need (`discover`). */
static void restart_saved(struct program *p)
{
    uint32_t detached = 0;

    end_process(p);
    boot(p, NULL);
    CHECK(vsr_client_import(p->client, p->image, p->image_size) == VSR_OK);
    for (uint32_t i = 0; i < drawn.lanes; ++i) {
        const struct vsr_client_lane_status status = status_of(p, &p->lanes[i]);

        CHECK(status.incarnation.lo == client_of(&p->lanes[i]));
        p->lanes[i].resume = false;
        detached += status.state == VSR_CLIENT_LANE_DETACHED ? 1u : 0u;
    }
    ioc.library.resumed++;
    ioc_trace("program %u crashes and restarts with its saved state, %u lanes "
              "detached",
              index_of(p) + 1, detached);
}

/* The requests that a crash without saved state would leave open for good. */
static uint32_t unanswered(const struct program *p)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < drawn.lanes; ++i) {
        const struct request *r = pending(p, &p->lanes[i]);

        count += r != NULL && r->lin.returned == LIN_NEVER ? 1u : 0u;
    }
    return count;
}

static bool may_restart_afresh(const struct program *p)
{
    return ioc.library.abandoned + unanswered(p) <= IOC_ABANDONED &&
           incarnations_count + drawn.lanes <= IOC_INCARNATIONS;
}

static void restart_afresh(struct program *p)
{
    const uint32_t abandoned = unanswered(p);

    ioc.library.abandoned += abandoned;
    end_process(p);
    boot_afresh(p);
    ioc.library.renewed++;
    ioc_trace("program %u crashes and restarts without its state, %u requests "
              "abandoned",
              index_of(p) + 1, abandoned);
}

/* -------------------------------------------------------------------------
 * The family
 * ---------------------------------------------------------------------- */

static void clients_open(void)
{
    iow.application = &kv_application;
    iow.read_ready = clients_read_ready;
}

/* What the programs may do now, by weight. */
struct choices {
    struct lane *idle[PROGRAMS * LANES];
    struct program *idle_program[PROGRAMS * LANES];
    uint32_t idle_count;
    struct program *reader[PROGRAMS];
    uint32_t reader_count;
    struct program *afresh[PROGRAMS];
    uint32_t afresh_count;
    uint32_t weights[4];
};

static struct choices choices(void)
{
    struct choices c;

    memset(&c, 0, sizeof(c));
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        struct program *p = &programs[i];

        for (uint32_t j = 0; j < drawn.lanes; ++j) {
            if (status_of(p, &p->lanes[j]).state == VSR_CLIENT_LANE_IDLE) {
                c.idle_program[c.idle_count] = p;
                c.idle[c.idle_count++] = &p->lanes[j];
            }
        }
        if (p->read == NULL) {
            c.reader[c.reader_count++] = p;
        }
        if (may_restart_afresh(p)) {
            c.afresh[c.afresh_count++] = p;
        }
    }
    c.weights[0] = c.idle_count > 0 ? 6 : 0;   /* A request. */
    c.weights[1] = c.reader_count > 0 ? 2 : 0; /* A read. */
    c.weights[2] = 1;                          /* A crash with saved state. */
    c.weights[3] = c.afresh_count > 0 ? 1 : 0; /* A crash without. */
    return c;
}

static uint32_t clients_weight(void)
{
    const struct choices c = choices();

    return c.weights[0] + c.weights[1] + c.weights[2] + c.weights[3];
}

static void clients_act(void)
{
    const struct choices c = choices();
    uint32_t pick =
        ioc_draw(c.weights[0] + c.weights[1] + c.weights[2] + c.weights[3]);

    if (pick < c.weights[0]) {
        const uint32_t i = ioc_draw(c.idle_count);

        begin(c.idle_program[i], c.idle[i]);
    } else if ((pick -= c.weights[0]) < c.weights[1]) {
        begin_read(c.reader[ioc_draw(c.reader_count)]);
    } else if ((pick -= c.weights[1]) < c.weights[2]) {
        restart_saved(&programs[ioc_draw(drawn.programs)]);
    } else {
        restart_afresh(c.afresh[ioc_draw(c.afresh_count)]);
    }
}

static void drive_lane(struct program *p, struct lane *lane)
{
    const uint32_t state = status_of(p, lane).state;

    if (state == VSR_CLIENT_LANE_DETACHED) {
        if (lane->resume || ioc.ending || ioc_draw(4) != 0) {
            resume(p, lane);
        } else {
            query(p, lane);
        }
    } else if (state == VSR_CLIENT_LANE_QUERYING &&
               iow_now() >= lane->query_deadline_ns) {
        resume(p, lane);
    } else if (state == VSR_CLIENT_LANE_IDLE && lane->quota > 0) {
        lane->quota--;
        begin(p, lane);
    }
}

static void clients_drive(void)
{
    for (uint32_t i = 0; i < arrivals_count; ++i) {
        feed(&arrivals[i]);
    }
    arrivals_count = 0;
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        struct program *p = &programs[i];
        struct vsr_client_outcome outcome;
        int due;

        discover(p);
        drive_read(p);
        for (uint32_t j = 0; j < drawn.lanes; ++j) {
            drive_lane(p, &p->lanes[j]);
        }
        while ((due = vsr_client_time(p->client, iow_now(), &outcome)) == 1) {
            CHECK(outcome.action == VSR_CLIENT_RETRY);
            act_on(p, &p->lanes[outcome.lane], &outcome, NULL);
        }
        CHECK(due == 0);
    }
}

/* I6 waits for each lane's open request and for one more. */
static void clients_demand(void)
{
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        for (uint32_t j = 0; j < drawn.lanes; ++j) {
            programs[i].lanes[j].quota = 1;
        }
    }
}

static bool clients_settled(void)
{
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        const struct program *p = &programs[i];

        for (uint32_t j = 0; j < drawn.lanes; ++j) {
            if (p->lanes[j].quota > 0 ||
                status_of(p, &p->lanes[j]).state != VSR_CLIENT_LANE_IDLE) {
                return false;
            }
        }
    }
    return true;
}

/* I10: every request, the abandoned ones with no response, and every
 * linearizable read that was answered. Causal reads are I9's alone. */
static void clients_finish(void)
{
    struct lin_op *ops;
    struct lin_failure failure = {0};
    size_t count = 0;
    int verdict;

    ops = malloc((requests_count + reads_count + 1) * sizeof(*ops));
    CHECK(ops != NULL);
    for (uint32_t i = 0; i < requests_count; ++i) {
        ops[count++] = requests[i].lin;
    }
    for (uint32_t i = 0; i < reads_count; ++i) {
        if (reads[i].state == READ_OBSERVED &&
            reads[i].consistency == VSR_READ_LINEARIZABLE) {
            ops[count++] = reads[i].lin;
        }
    }
    verdict = lin_check(ops, count, model, NULL, &failure);
    if (verdict != 0) {
        if (verdict == 1) {
            fprintf(stderr,
                    "I10: key k%u is not linearizable, at '%s' invoked at "
                    "%" PRIu64 " ns:\n",
                    failure.key, ops[failure.op].command,
                    ops[failure.op].invoked);
        } else {
            fprintf(stderr, "I10: key k%u has %u operations open at once:\n",
                    failure.key, failure.open);
        }
        lin_print(stderr, ops, count, failure.key);
        CHECK(false);
    }
    free(ops);
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        free(programs[i].arena);
        programs[i].arena = NULL;
        programs[i].client = NULL;
    }
    ioc_trace("I10: %zu operations linearizable", count);
}

static void clients_dump(void)
{
    for (uint32_t i = 0; i < drawn.programs; ++i) {
        const struct program *p = &programs[i];
        struct vsr_client_status client;

        vsr_client_get_status(p->client, &client);
        fprintf(stderr,
                "program %u: epoch %" PRIu64 " primary %" PRIu64
                " min_op %" PRIu64 " read open %d members",
                i + 1, client.epoch, client.primary, client.min_op,
                p->read != NULL);
        for (uint32_t j = 0;
             client.membership != NULL && j < client.membership->count; ++j) {
            fprintf(stderr, " %" PRIu64, client.membership->members[j].id);
        }
        fputc('\n', stderr);
        for (uint32_t j = 0; j < drawn.lanes; ++j) {
            const struct vsr_client_lane_status s = status_of(p, &p->lanes[j]);

            fprintf(stderr,
                    "  lane %u: client %" PRIu64 " state %u pending %" PRIu64
                    " attempts %u at member %" PRIu64 " deadline %" PRIu64
                    " ns quota %u\n",
                    j + 1, client_of(&p->lanes[j]), s.state, s.pending_number,
                    s.attempts, s.replica, s.deadline_ns, p->lanes[j].quota);
        }
    }
}

const struct ioc_family ioc_clients = {.name = "clients",
                                       .flag = IOC_LIBRARY,
                                       .configure = clients_configure,
                                       .weight = clients_weight,
                                       .act = clients_act,
                                       .open = clients_open,
                                       .drive = clients_drive,
                                       .reply = clients_reply,
                                       .demand = clients_demand,
                                       .settled = clients_settled,
                                       .finish = clients_finish,
                                       .dump = clients_dump};

/* -------------------------------------------------------------------------
 * The examples
 * ---------------------------------------------------------------------- */

static struct ioc_configuration example_group(uint64_t epoch, uint64_t a,
                                              uint64_t b, uint64_t c)
{
    const struct ioc_configuration group = {
        .epoch = epoch,
        .count = 3,
        .f = 1,
        .members = {{a, VSR_MEMBER_FULL, 0},
                    {b, VSR_MEMBER_FULL, 0},
                    {c, VSR_MEMBER_FULL, 0}}};

    return group;
}

/* A program that knew {1, 2, 3} restarts with its saved state once the group is
 * at `known`, and begins a request on its one lane. */
static struct vsr_client_attempt example_begin(struct program *p,
                                               const struct vsr_blob *body)
{
    const struct ioc_configuration first = example_group(0, 1, 2, 3);
    const struct vsr_membership seed = ioc_membership(&first);
    struct vsr_client_attempt attempt;

    boot(p, &seed);
    open_lanes(p);
    restart_saved(p);
    discover(p);
    CHECK(vsr_client_begin(p->client, p->lanes[0].handle, VSR_REQUEST_COMMAND,
                           body, 1, &attempt) == VSR_OK);
    return attempt;
}

void ioc_clients_examples(void)
{
    struct program *p = &programs[0];
    const struct vsr_span span = {"get k0", 6};
    const struct vsr_blob body = {&span, 6, 1, 0};
    struct vsr_client_attempt attempt;
    struct vsr_client_outcome outcome;
    struct vsr_membership now;
    struct vsr_reply reply = {0};

    memset(&ioc, 0, sizeof(ioc));
    drawn.lanes = 1;
    drawn.timeout_ns = ioc.sizes.retry_ns = ioc.sizes.view_timeout_ns = IOW_MS;

    /* Idle while {1, 2, 3} becomes {1, 2, 4} and then {1, 4, 5}, it gets no
     * help: it sends to 1 in epoch 0, and follows its NEW_EPOCH to 4. */
    ioc.known = example_group(2, 1, 4, 5);
    attempt = example_begin(p, &body);
    CHECK(ioc.library.learned == 0);
    CHECK(attempt.replica == 1 && attempt.request.epoch == 0);
    now = ioc_membership(&ioc.known);
    reply.request = attempt.request.id;
    reply.status = VSR_REPLY_NEW_EPOCH;
    reply.primary = 4;
    reply.membership = &now;
    CHECK(vsr_client_reply(p->client, p->lanes[0].handle, &reply, 2,
                           &outcome) == VSR_OK);
    CHECK(outcome.action == VSR_CLIENT_RETRY && outcome.attempt.replica == 4 &&
          outcome.attempt.request.epoch == 2);
    free(p->arena);

    /* Idle until the group is {4, 5, 6}, it is told, once. */
    ioc.known = example_group(3, 4, 5, 6);
    attempt = example_begin(p, &body);
    CHECK(ioc.library.learned == 1);
    CHECK(attempt.replica == 4 && attempt.request.epoch == 3);
    discover(p);
    CHECK(ioc.library.learned == 1);
    free(p->arena);
    memset(programs, 0, sizeof(programs));
    incarnations_count = 0;
    memset(&ioc, 0, sizeof(ioc));
}
