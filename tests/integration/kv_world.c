#include "config.h"

#include "lib/check.h"
#include "lib/io_world.h"
#include "lib/kv_application.h"
#include "vsr.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * io_world's seam for an application (iow.application), over simulated groups
 * of three that run the key-value store of tests/lib/kv_application.c: the
 * results that replies carry, the images that checkpoints carry through a
 * crash and a fetch, the state a READ_READY shows, and the submissions a
 * remote client needs (iow_submit_request, iow_client_query,
 * iow_read_barrier). The harness's own oracles (docs/design/harnesses.md, W1
 * to W5 and W7) run beside it, and W8 at the end of each test.
 *
 * IOW_TEST=name runs one test; IOW_SEED=n shifts every test's seed;
 * IOW_TRACE=1 prints the simulation's trace.
 */

static uint64_t seed_base;

static uint64_t seed(uint64_t own)
{
    return seed_base != 0 ? seed_base * 1000u + own : own;
}

/* The last REPLY and the last READ_READY seen, each copied. */
static struct {
    const struct iow_app *app;
    uint64_t route;
    uint32_t status;
    uint32_t flags;
    struct vsr_request_id request;
    uint64_t view;
    uint64_t op;
    int32_t code;
    char text[IOW_RESULT_MAX + 1];
} answer;

static struct {
    const struct iow_app *app;
    struct vsr_read_fence fence;
    uint64_t applied_op;
    char k1[KV_VALUE_BYTES];
} ready;

static void on_reply(struct iow_app *app, uint64_t route,
                     const struct vsr_reply *reply)
{
    const struct vsr_blob *data = &reply->result.data;
    size_t filled = 0;

    memset(&answer, 0, sizeof(answer));
    answer.app = app;
    answer.route = route;
    answer.status = reply->status;
    answer.flags = reply->flags;
    answer.request = reply->request;
    answer.view = reply->view;
    answer.op = reply->op;
    answer.code = reply->result.code;
    CHECK(data->size <= IOW_RESULT_MAX);
    for (uint32_t i = 0; i < data->count; ++i) {
        memcpy(answer.text + filled, data->spans[i].data, data->spans[i].size);
        filled += data->spans[i].size;
    }
}

static void on_read_ready(struct iow_app *app,
                          const struct vsr_read_fence *fence)
{
    const char *value = kv_get(app->state, "k1");

    ready.app = app;
    ready.fence = *fence;
    ready.applied_op = app->applied_op;
    snprintf(ready.k1, sizeof(ready.k1), "%s", value == NULL ? "" : value);
}

struct wanted {
    const struct iow_app *app;
    uint64_t id;
};

static bool answered(void *ctx)
{
    const struct wanted *want = ctx;

    return answer.app == want->app && answer.route == want->id;
}

static bool is_ready(void *ctx)
{
    const struct wanted *want = ctx;

    return ready.app == want->app && ready.fence.cookie == want->id;
}

static void wait_for(iow_predicate until, const struct iow_app *app,
                     uint64_t id)
{
    struct wanted want = {app, id};

    if (!iow_run_until(until, &want, 20000 * IOW_MS)) {
        iow_dump_node(app->node);
        CHECK(false);
    }
}

static struct iow_group open_group(uint64_t own, uint32_t nodes)
{
    iow_open_sim(nodes, seed(own), NULL);
    iow.application = &kv_application;
    iow.reply = on_reply;
    iow.read_ready = on_read_ready;
    memset(&answer, 0, sizeof(answer));
    memset(&ready, 0, sizeof(ready));
    return iow_group_open(3, iow_cluster(1));
}

static struct iow_app *backup_of(const struct iow_group *g)
{
    const struct iow_app *primary = iow_group_primary(g);

    CHECK(primary != NULL);
    return g->apps[0] == primary ? g->apps[1] : g->apps[0];
}

/* Runs `text` as request `number` of `client` at the primary, and checks the
 * result that the answer carries. The body goes in two spans, and everything
 * the caller owns is overwritten right after the submission. */
static void run(const struct iow_group *g, uint64_t client, uint64_t number,
                const char *text, const char *result)
{
    struct iow_app *primary = iow_group_primary(g);
    const size_t size = strlen(text);
    char bytes[KV_KEY_BYTES + KV_VALUE_BYTES];
    struct vsr_span spans[2] = {{bytes, 3}, {bytes + 3, size - 3}};
    struct vsr_blob body = {spans, size, 2, 0};
    struct vsr_request request;
    uint64_t route;

    CHECK(primary != NULL && size > 3 && size <= sizeof(bytes));
    memcpy(bytes, text, size);
    memset(&request, 0, sizeof(request));
    request.id.client = iow_client(client);
    request.id.number = number;
    request.epoch = primary->status.epoch;
    request.type = VSR_REQUEST_COMMAND;
    request.body = &body;
    route = iow_submit_request(primary, &request);
    memset(bytes, '#', sizeof(bytes));
    memset(spans, 0, sizeof(spans));
    memset(&body, 0, sizeof(body));
    memset(&request, 0, sizeof(request));
    wait_for(answered, primary, route);
    CHECK(answer.status == VSR_REPLY_OK);
    CHECK((answer.flags & VSR_REPLY_EXECUTED) != 0);
    CHECK(answer.code == KV_RESULT_OK);
    if (strcmp(answer.text, result) != 0) {
        fprintf(stderr, "'%s' gave '%s', not '%s'\n", text, answer.text,
                result);
        CHECK(false);
    }
}

static uint64_t committed_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.committed;
}

struct reached {
    const struct iow_group *g;
    uint64_t op;
};

static bool all_applied(void *ctx)
{
    const struct reached *want = ctx;

    return iow_group_applied(want->g, want->op);
}

static bool all_anchored(void *ctx)
{
    const struct reached *want = ctx;

    for (uint32_t i = 0; i < want->g->count; ++i) {
        struct vsr_status core;

        vsr_io_replica_status(want->g->apps[i]->replica, &core, NULL);
        if (core.checkpoint_op < want->op) {
            return false;
        }
    }
    return true;
}

/* Every attached member applies what the primary committed. */
static uint64_t settle(const struct iow_group *g)
{
    struct reached want = {g, committed_of(iow_group_primary(g))};

    CHECK(iow_run_until(all_applied, &want, 20000 * IOW_MS));
    return want.op;
}

/* Every member checkpoints at the primary's commitment, which it returns. */
static uint64_t checkpoint(const struct iow_group *g)
{
    struct reached want = {g, settle(g)};

    for (uint32_t i = 0; i < g->count; ++i) {
        iow_core_event(g->apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
    }
    CHECK(iow_run_until(all_anchored, &want, 5000 * IOW_MS));
    return want.op;
}

/* Every member holds this map. */
static void check_maps(const struct iow_group *g, const char *expected)
{
    (void)settle(g);
    for (uint32_t i = 0; i < g->count; ++i) {
        char buffer[256];
        const char *map = kv_format(g->apps[i]->state, buffer, sizeof(buffer));

        if (strcmp(map, expected) != 0) {
            fprintf(stderr, "member %u holds '%s', not '%s'\n", i + 1, map,
                    expected);
            CHECK(false);
        }
    }
}

static void finish(struct iow_group *g)
{
    (void)settle(g);
    iow_check_answers(g);
    iow_group_close(g);
    iow_close();
}

/* Replies carry the application's results, a retry the same op, code and
 * result without another execution (W3), and a query tells a client that has
 * a completed request from an unknown one. */
static void test_results(void)
{
    struct iow_group g = open_group(1, 3);
    struct iow_app *primary;
    uint64_t op;
    uint64_t route;

    run(&g, 1, 1, "set k1 a", "a");
    run(&g, 2, 1, "incr k2", "1");
    op = answer.op;
    run(&g, 2, 1, "incr k2", "1");
    CHECK(answer.op == op);
    run(&g, 2, 2, "incr k2", "2");
    CHECK(answer.op > op);
    op = answer.op;
    run(&g, 3, 1, "get k9", "(nil)");
    check_maps(&g, "k1=a k2=2");

    primary = iow_group_primary(&g);
    route = iow_client_query(primary, iow_client(2));
    wait_for(answered, primary, route);
    CHECK(answer.status == VSR_REPLY_CLIENT_STATE);
    CHECK((answer.flags & VSR_REPLY_EXECUTED) != 0);
    CHECK(answer.request.number == 2 && answer.op == op);
    CHECK(strcmp(answer.text, "2") == 0);
    route = iow_client_query(primary, iow_client(9));
    wait_for(answered, primary, route);
    CHECK(answer.status == VSR_REPLY_CLIENT_UNKNOWN);
    CHECK((answer.flags & VSR_REPLY_EXECUTED) == 0);
    finish(&g);
}

/* A READ_READY shows the state at its fence: a linearizable read's at the
 * primary holds the last value set, and a causal one's at a backup that is
 * still behind `min_op` waits for that op. A backup refuses a linearizable
 * read, under the read's cookie. */
static void test_reads(void)
{
    struct iow_group g = open_group(2, 3);
    struct iow_app *primary = iow_group_primary(&g);
    struct iow_app *backup = backup_of(&g);
    struct vsr_read_barrier barrier = {0, VSR_NO_DEADLINE,
                                       VSR_READ_LINEARIZABLE, 0};
    uint64_t cookie;

    run(&g, 1, 1, "set k1 a", "a");
    run(&g, 1, 2, "set k1 b", "b");
    cookie = iow_read_barrier(primary, &barrier);
    wait_for(is_ready, primary, cookie);
    CHECK(ready.applied_op == ready.fence.applied);
    CHECK(ready.fence.applied >= answer.op);
    CHECK(strcmp(ready.k1, "b") == 0);

    (void)settle(&g);
    run(&g, 1, 3, "set k1 c", "c");
    CHECK(backup->applied_op < answer.op);
    barrier.min_op = answer.op;
    barrier.restart = VSR_VIEW_RESTART(answer.view);
    barrier.consistency = VSR_READ_CAUSAL;
    cookie = iow_read_barrier(backup, &barrier);
    memset(&barrier, 0, sizeof(barrier)); /* The world took a copy. */
    wait_for(is_ready, backup, cookie);
    CHECK(ready.applied_op == ready.fence.applied);
    CHECK(ready.fence.applied >= answer.op);
    CHECK(strcmp(ready.k1, "c") == 0);

    barrier.deadline_ns = VSR_NO_DEADLINE;
    barrier.consistency = VSR_READ_LINEARIZABLE;
    cookie = iow_read_barrier(backup, &barrier);
    wait_for(answered, backup, cookie);
    CHECK(answer.status == VSR_REPLY_NOT_PRIMARY);
    CHECK(backup->read_ready == 1);
    finish(&g);
}

/* A crash takes a member's state back to genesis. It recovers from its own
 * checkpoint: one INSTALL of the image it synced, no FETCH, then a replay of
 * the commands after it. The older checkpoint's image has no k2, and an
 * image of a later op would count it twice. */
static void test_recovery(void)
{
    struct iow_group g = open_group(3, 3);
    struct iow_app *member = backup_of(&g);
    struct iow_node *n = member->node;
    const uint64_t replica = member->options.core.replica;
    char buffer[64];
    uint64_t at;

    run(&g, 1, 1, "set k1 a", "a");
    (void)checkpoint(&g);
    run(&g, 2, 1, "incr k2", "1");
    at = checkpoint(&g);
    run(&g, 2, 2, "incr k2", "2");
    (void)settle(&g);
    iow_run_for(500 * IOW_MS); /* All of it is on media. */
    iow_crash(n);
    CHECK(strcmp(kv_format(member->state, buffer, sizeof(buffer)), "(empty)") ==
          0);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    run(&g, 1, 2, "set k3 c", "c");
    iow_restart(n);
    g.apps[replica - 1] = member =
        iow_attach(n, 0, iow_cluster(1), replica, 3, VSR_START_RECOVER);
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    check_maps(&g, "k1=a k2=2 k3=c");
    CHECK(member->recovered_checkpoint_op == at);
    CHECK(member->installs == 1 && member->fetches == 0);
    CHECK(member->installed.hi == member->recovered_checkpoint.hi &&
          member->installed.lo == member->recovered_checkpoint.lo);
    CHECK(member->commands == 2);
    finish(&g);
}

/* A learner has only a member's checkpoint to start from: it fetches the
 * image, over a caller stream or at once, installs it, and replays the rest. */
static void test_fetch(void)
{
    for (uint32_t stream = 0; stream < 2; ++stream) {
        struct iow_group g = open_group(4 + stream, 4);
        struct iow_app *learner;

        run(&g, 1, 1, "set k1 a", "a");
        run(&g, 2, 1, "incr k2", "1");
        (void)checkpoint(&g);
        run(&g, 2, 2, "incr k2", "2");
        iow_authorize(iow_cluster(1), 4, 4);
        learner = iow_attach(iow_node_open(3), 0, iow_cluster(1), 4, 3,
                             VSR_START_JOIN);
        learner->fetch_by_stream = stream != 0;
        g.apps[g.count++] = learner;
        check_maps(&g, "k1=a k2=2");
        CHECK(learner->fetches_ok >= 1 && learner->installs >= 1);
        CHECK(learner->installed.hi != 0 || learner->installed.lo != 0);
        CHECK(learner->commands == 1);
        CHECK((learner->node->stream_ends != 0) == learner->fetch_by_stream);
        finish(&g);
    }
}

int main(void)
{
    const char *only = getenv("IOW_TEST");
    const char *seed_env = getenv("IOW_SEED");

    seed_base = seed_env != NULL ? strtoull(seed_env, NULL, 10) : 0;
#define RUN(test)                                                              \
    do {                                                                       \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            test();                                                            \
            printf("%s: ok\n", #test);                                         \
        }                                                                      \
    } while (0)
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(test_results);
    RUN(test_reads);
    RUN(test_recovery);
    RUN(test_fetch);
#undef RUN
    return 0;
}
