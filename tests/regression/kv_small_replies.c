#include "config.h"

#include "lib/check.h"
#include "lib/io_world.h"
#include "lib/kv_application.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* Small all-pool PREPAREs and PREPARE_OKs used to go zero-copy and keep
 * the next request waiting for TCP's delayed ACK. Drive the real link
 * classifier over virtual TCP with kv's timing and send threshold. */
enum { REPLICAS = 3, SAMPLES = 16, REPLY_LIMIT_MS = 5 };

static struct {
    struct iow_app *primary;
    struct vsr_request_id id;
    uint64_t route;
    uint64_t op;
    uint64_t received_ns;
    bool received;
} pending;

static void on_reply(struct iow_app *app, uint64_t route,
                     const struct vsr_reply *reply)
{
    const uint64_t now = iow_now();
    const struct vsr_blob *result = &reply->result.data;
    char expected[KV_VALUE_BYTES];
    size_t offset = 0;
    int length =
        snprintf(expected, sizeof(expected), "%" PRIu64, pending.id.number);

    CHECK(!pending.received && app == pending.primary &&
          route == pending.route);
    CHECK(reply->request.client.hi == pending.id.client.hi);
    CHECK(reply->request.client.lo == pending.id.client.lo);
    CHECK(reply->request.number == pending.id.number);
    CHECK(reply->status == VSR_REPLY_OK);
    CHECK((reply->flags & VSR_REPLY_EXECUTED) != 0);
    CHECK(reply->result.code == KV_RESULT_OK && reply->op > pending.op);
    CHECK(length > 0 && (size_t)length < sizeof(expected));
    CHECK(result->size == (size_t)length);
    for (uint32_t i = 0; i < result->count; ++i) {
        const struct vsr_span *span = &result->spans[i];

        CHECK(span->size <= result->size - offset);
        CHECK(memcmp(span->data, expected + offset, span->size) == 0);
        offset += span->size;
    }
    CHECK(offset == result->size);
    pending.op = reply->op;
    pending.received_ns = now;
    pending.received = true;
}

static bool answered(void *ctx)
{
    (void)ctx;
    return pending.received;
}

static uint64_t increment(uint64_t number)
{
    const char command[] = "incr counter";
    const struct vsr_span span = {command, sizeof(command) - 1};
    const struct vsr_blob body = {&span, span.size, 1, 0};
    struct vsr_request request = {0};
    uint64_t submitted_ns;

    pending.id = (struct vsr_request_id){iow_client(1), number};
    pending.received = false;
    request.id = pending.id;
    request.epoch = pending.primary->status.epoch;
    request.type = VSR_REQUEST_COMMAND;
    request.body = &body;
    submitted_ns = iow_now();
    pending.route = iow_submit_request(pending.primary, &request);
    /* Wait long enough to see the late reply in the negative control. Use
     * the callback's clock because the driver can advance after a reply. */
    CHECK(iow_run_until(answered, NULL, 1000 * IOW_MS));
    return pending.received_ns - submitted_ns;
}

static bool all_applied(void *ctx)
{
    return iow_group_applied(ctx, pending.op);
}

int main(void)
{
    const struct vsr_id cluster = iow_cluster(1);
    struct iow_group group = {.count = REPLICAS};
    char final_value[KV_VALUE_BYTES];
    uint64_t min_ns = UINT64_MAX;
    uint64_t max_ns = 0;

    iow_open_sim_with_ack(REPLICAS, 1, NULL, 512, 40 * IOW_MS);
    iow.application = &kv_application;
    iow.reply = on_reply;
    /* Match kv's protocol settings; leave harness capacities in place. */
    iow.durability = VSR_REPLICATED;
    iow.heartbeat_ns = 50 * IOW_MS;
    iow.view_timeout_ns = 1000 * IOW_MS;
    iow.retry_ns = 100 * IOW_MS;
    iow.transfer_timeout_ns = 2000 * IOW_MS;
    iow.handshake_timeout_ns = 1000 * IOW_MS;
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        struct vsr_io_options options = iow_engine_options(&iow.node[i]);

        options.connect_backoff_ns = 20 * IOW_MS;
        options.zero_copy_bytes = 16 * 1024;
        iow_node_open_with(i, &options);
    }
    iow_mesh(REPLICAS, cluster);
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        group.apps[i] = iow_attach(&iow.node[i], 0, cluster, i + 1, REPLICAS,
                                   VSR_START_NEW);
    }
    CHECK(iow_run_until(iow_group_normal, &group, 1000 * IOW_MS));
    pending.primary = iow_group_primary(&group);
    CHECK(pending.primary != NULL);

    (void)increment(1); /* Warm up the links, but do not drain them. */
    for (uint64_t number = 2; number <= SAMPLES + 1; ++number) {
        uint64_t elapsed_ns = increment(number);
        const uint64_t limit_ns = REPLY_LIMIT_MS * IOW_MS;

        if (elapsed_ns >= limit_ns) {
            fprintf(stderr,
                    "request %" PRIu64 " replied in %" PRIu64
                    " ns (must be under %" PRIu64 " ns)\n",
                    number, elapsed_ns, limit_ns);
        }
        CHECK(elapsed_ns < limit_ns);
        min_ns = elapsed_ns < min_ns ? elapsed_ns : min_ns;
        max_ns = elapsed_ns > max_ns ? elapsed_ns : max_ns;
    }

    /* Settle only after all the samples: every replica executes each distinct
     * request exactly once, including the warmup. */
    CHECK(iow_run_until(all_applied, &group, 1000 * IOW_MS));
    snprintf(final_value, sizeof(final_value), "%d", SAMPLES + 1);
    for (uint32_t i = 0; i < REPLICAS; ++i) {
        const struct kv *state = group.apps[i]->state;
        const char *value = kv_get(state, "counter");

        CHECK(state->commands == SAMPLES + 1);
        CHECK(value != NULL && strcmp(value, final_value) == 0);
    }
    iow_check_answers(&group);
    iow_group_close(&group);
    iow_close();
    printf("%d sequential replies: %" PRIu64 " to %" PRIu64
           " ns in virtual time\n",
           SAMPLES, min_ns, max_ns);
    return 0;
}
