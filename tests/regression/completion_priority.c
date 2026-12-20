#include "config.h"

#include "lib/check.h"
#include "lib/io_world.h"
#include "vsr-io.h"

#include <stdio.h>

/* The io_world caller stall exposed by iocluster 11 1 200 quiet 1951
 * without its transport's load-shedding limit: with the only route waiting
 * on APPLY and the regular ring full, an unaccepted REQUEST must not keep
 * the caller from offering that APPLY's COMPLETE. STOP for a different
 * replica sharing the engine has the same priority over a blocked request.
 * On STOP only that replica's unaccepted requests are abandoned. Check
 * replies in request order and the return of every lease. */

enum { EVENTS = 4, REQUESTS = 1 + EVENTS + 2 };
static uint64_t routes[REQUESTS];
static uint32_t replies;

static void reply(struct iow_app *app, uint64_t route,
                  const struct vsr_reply *result)
{
    CHECK(app->index == 0);
    CHECK(replies < REQUESTS && route == routes[replies]);
    CHECK(result->status == VSR_REPLY_OK);
    CHECK(result->op == replies + 1);
    replies++;
}

static bool apply_held(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->held_apply != 0;
}

static bool answered(void *ctx)
{
    const struct iow_app *app = ctx;

    return app->replies == REQUESTS;
}

static void run(bool stop)
{
    struct iow_node *node;
    struct iow_app *primary;
    struct iow_app *other = NULL;
    struct vsr_io_event events[REQUESTS - 1];
    uint32_t consumed = 0;

    iow_open_sim(1, 11, NULL);
    iow.limits.pending_requests = 1;
    iow.io_limits.events = EVENTS;
    node = iow_node_open(0);
    primary = iow_attach(node, 0, iow_cluster(1), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(iow_app_normal, primary, 1000 * IOW_MS));
    if (stop) {
        other = iow_attach(node, 1, iow_cluster(2), 1, 1, VSR_START_NEW);
        CHECK(iow_run_until(iow_app_normal, other, 1000 * IOW_MS));
    }

    replies = 0;
    iow.reply = reply;
    primary->hold_apply = true;
    routes[0] = iow_request(primary, 1, 1);
    CHECK(iow_run_until(apply_held, primary, 1000 * IOW_MS));
    CHECK(replies == 0);

    /* Fill the engine's ring and hand only the unaccepted suffix to the
     * caller's queue. Polling alone can't admit either retained request. */
    for (uint32_t i = 0; i < REQUESTS - 1; ++i) {
        iow_make_request(primary, i + 2, 1, &events[i]);
        routes[i + 1] = events[i].event.id;
    }
    CHECK(iow_submit(node, events, REQUESTS - 1, &consumed) == VSR_AGAIN);
    CHECK(consumed == EVENTS);
    for (uint32_t i = consumed; i < REQUESTS - 1; ++i) {
        iow_queue(node, &events[i]);
        if (other != NULL && i == consumed) {
            (void)iow_request(other, 1, 1);
        }
    }
    iow_iterate(node);
    CHECK(node->pending_count == (stop ? 3u : 2u) && replies == 0);
    CHECK(iow_leases_out(primary) >= REQUESTS - 1);

    if (other != NULL) {
        /* The caller can reclaim this replica's unaccepted request itself,
         * without offering it after STOP or dropping the primary's requests. */
        CHECK(iow_leases_out(other) == 1);
        iow_core_event(other, VSR_EVENT_STOP, 0, 0, NULL, 0);
        CHECK(iow_leases_out(other) == 0);
        CHECK(iow_run_until(iow_app_stopped, other, 1000 * IOW_MS));
        CHECK(primary->held_apply != 0 && node->pending_count == 2);
        CHECK(replies == 0);
        iow_detach(other);
    }

    primary->hold_apply = false;
    iow_complete_held_apply(primary);
    if (!iow_run_until(answered, primary, 1000 * IOW_MS)) {
        fprintf(stderr, "held APPLY completed, but only %u of %d replies\n",
                replies, REQUESTS);
        iow_dump_node(node);
        CHECK(false);
    }
    CHECK(node->pending_count == 0);
    CHECK(primary->applied_op == REQUESTS);
    /* The log cache may still hold request leases until STOP. */
    iow_stop(primary);
    CHECK(iow_leases_out(primary) == 0);
    iow_detach(primary);
    iow_close_node(node);
    iow_close();
}

int main(void)
{
    run(false);
    run(true);
    puts("COMPLETE and STOP bypass blocked requests: ok");
    return 0;
}
