#include "config.h"

#include "io/slots.h"
#include "lib/check.h"
#include "lib/faulty_executor.h"
#include "lib/io_world.h"
#include "vsr-io.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * A replicated group over real rings: three engines in this thread, each
 * on its own io_uring, linked over abstract AF_UNIX sockets (which take no
 * zero-copy send, so the links fall back to plain sends;
 * decisions/send-flag-rule), their stores in a temporary directory under
 * the build tree, with the purity guard armed around every primitive over
 * the ring (tests/lib/io_world). Faults come from the seeded
 * fault-injecting wrapper (delayed completions, cancelled receives) and
 * from the harness's targeted rules (a failed takeover, a failed slot
 * clear, a failed write during the log's creation, held record writes).
 * Exits 77 when no ring can be made. Pools are small: registered memory
 * counts against RLIMIT_MEMLOCK, per user.
 *
 * The scenarios: the group under delayed completions and cancelled
 * receives, then a backup's crash (its ring closed and its engine
 * abandoned, never deinitialized) and RECOVER over a new ring; failed
 * takeovers (a chained FILES_UPDATE failing in the kernel) and failed slot
 * clears, with no descriptor leaked; a write error during the log's
 * creation (decisions/no-split-writes) with STOP and detach still
 * finishing; a STOP with record writes held and the write-behind
 * full; a replicated backup whose record writes fail for a while, then its
 * crash and RECOVER, catching up through the group (the scenario that found the
 * comparison LOAD order bug of tests/regression/compare_load_order).
 * Separate cases drive bare engines over loopback TCP to check listener
 * restart through TIME_WAIT and exclusion of a second live listener
 * (decisions/listener-address-reuse).
 *
 * IOW_TEST=name runs one test; IOW_SEED=n changes the wrapper's seed.
 */

static uint64_t seed_base = 1;

/* Small pools and slower timers than the simulation's: real time, and a
 * sanitized build. */
static bool world(uint32_t nodes)
{
    struct vsr_io_limits *l = &iow.io_limits;

    if (!iow_open_uring(nodes, seed_base)) {
        return false;
    }
    l->replicas = 1;
    l->links = 4;
    l->streams = 2;
    l->stream_window = 2;
    l->caller_slabs = 0;
    l->slabs = 2 * l->links + l->streams * (l->stream_window + 1) +
               4 * l->replicas + 5 + 2 +
               l->replicas * (iow.limits.input_leases + l->events);
    l->buffer_regions = 2;
    iow.limits.pinned_payload_bytes = 32768;
    iow.heartbeat_ns = 20 * IOW_MS;
    iow.view_timeout_ns = 400 * IOW_MS;
    iow.retry_ns = 10 * IOW_MS;
    iow.transfer_timeout_ns = 400 * IOW_MS;
    iow.handshake_timeout_ns = 1000 * IOW_MS;
    return true;
}

static uint64_t committed_of(const struct iow_app *app)
{
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.committed;
}

struct caught_up {
    const struct iow_app *app;
    uint64_t op;
};

static bool app_caught_up(void *ctx)
{
    const struct caught_up *want = ctx;

    return want->app->attached && want->app->applied_op >= want->op;
}

static void wait_caught_up(struct iow_app *app, uint64_t op)
{
    struct caught_up want = {app, op};

    if (!iow_run_until(app_caught_up, &want, 20000 * IOW_MS)) {
        iow_dump_node(app->node);
        CHECK(false);
    }
}

/* Descriptors of this process: a test that closes every engine and ring
 * must leave as many as it found (a failed takeover must still close the
 * raw socket it could not install). */
static uint32_t open_descriptors(void)
{
    DIR *dir = opendir("/proc/self/fd");
    uint32_t count = 0;

    CHECK(dir != NULL);
    while (readdir(dir) != NULL) {
        count++;
    }
    CHECK(closedir(dir) == 0);
    return count;
}

/* -------------------------------------------------------------------------
 * A group under the fault wrapper
 * ---------------------------------------------------------------------- */

/* Three replicas on three rings commit, checkpoint and commit again while
 * the fault wrapper delays completions (by up to four reaps) and cancels
 * receives under every engine: links are lost and redialed, SENDs retried,
 * and every replica still applies the same history; a backup then crashes
 * (its ring closed, its engine abandoned) and recovers from its log over a
 * new ring. */
static void test_group_faults(void)
{
    struct faulty_executor_options faults;
    struct faulty_executor_stats stats;
    struct iow_group g;
    struct iow_app *primary;
    struct iow_node *n;
    uint64_t committed;
    uint32_t index;

    if (!world(3)) {
        exit(77);
    }
    memset(&faults, 0, sizeof(faults));
    faults.delay_ppm = 100000;
    faults.delay_reaps_max = 4;
    faults.cancel_recv_ppm = 100000;
    for (uint32_t i = 0; i < 3; ++i) {
        faults.seed = seed_base * 10u + i;
        iow_node_faulty(i, &faults);
    }
    g = iow_group_open(3, iow_cluster(1));
    iow_group_commit(&g, 12);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    committed = committed_of(primary);
    for (uint32_t i = 0; i < 3; ++i) {
        wait_caught_up(g.apps[i], committed);
        iow_core_event(g.apps[i], VSR_EVENT_CHECKPOINT, 0, 0, NULL, 0);
    }
    iow_group_commit(&g, 6);
    for (uint32_t i = 0; i < 3; ++i) {
        faulty_executor_stats(iow.node[i].faulty, &stats);
        CHECK(stats.delayed > 0);
    }
    /* A backup crashes and recovers from its log. */
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = (primary->node->index + 1) % 3;
    n = &iow.node[index];
    iow_crash(n);
    iow_group_commit(&g, 3);
    iow_restart(n);
    iow_replica_options(&n->apps[0], iow_cluster(1), index + 1, 3,
                        VSR_START_RECOVER, 0);
    g.apps[index] = iow_attach_with(n, 0);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    iow_group_commit(&g, 3);
    for (uint32_t i = 0; i < 3; ++i) {
        faulty_executor_stats(iow.node[i].faulty, &stats);
        printf("  node %u: delayed %" PRIu64 ", cancelled %" PRIu64 "\n", i,
               stats.delayed, stats.cancelled);
    }
    iow_group_close(&g);
    iow_close();
}

struct store_match {
    uint8_t kind;
};

/* A store record of one slot kind (WRITE, SUPER, FLUSH, ...). */
static bool store_record(void *ctx, const struct vsr_io_sqe *sqe)
{
    const struct store_match *m = ctx;

    return VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
           iow_slot_kind(sqe->user_data) == m->kind;
}

static bool store_waits(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.error == 0);
    return store.waiting == EIO;
}

static bool store_written(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_io_store_status store;

    vsr_io_replica_status(app->replica, NULL, &store);
    return store.waiting == 0 && store.unwritten_bytes == 0;
}

/* A replicated group with a backup whose record writes fail for a while: it
 * goes on applying, the group commits, and the backup writes everything once
 * the writes succeed. After a crash it recovers what reached its disk and
 * catches up through the group. */
static void test_write_errors(void)
{
    struct iow_group g;
    struct iow_app *primary;
    struct iow_node *n;
    struct store_match write = {VSR_IO_SLOT_WRITE};
    uint64_t committed;
    uint32_t index;

    if (!world(3)) {
        exit(77);
    }
    iow.durability = VSR_REPLICATED;
    g = iow_group_open(3, iow_cluster(5));
    iow_group_commit(&g, 4);
    primary = iow_group_primary(&g);
    CHECK(primary != NULL);
    index = (primary->node->index + 1) % 3;
    n = &iow.node[index];
    iow_rule(n, store_record, &write, IOW_FAIL, -EIO, 6);
    iow_group_commit(&g, 6);
    /* The primary and the other backup commit without this backup, so its
     * failed record write may still be on its way. */
    CHECK(iow_run_until(store_waits, g.apps[index], 10000 * IOW_MS));
    CHECK(iow_run_until(store_written, g.apps[index], 10000 * IOW_MS));
    CHECK(iow_rule_hits(n) == 6);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    iow_crash(n);
    iow_restart(n);
    iow_replica_options(&n->apps[0], iow_cluster(5), index + 1, 3,
                        VSR_START_RECOVER, 0);
    g.apps[index] = iow_attach_with(n, 0);
    iow_group_commit(&g, 2);
    committed = committed_of(iow_group_primary(&g));
    wait_caught_up(g.apps[index], committed);
    iow_group_close(&g);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Failed registrations
 * ---------------------------------------------------------------------- */

/* A link's takeover FILES_UPDATE, LINKed to the CLOSE of its raw socket. */
static bool takeover(void *ctx, const struct vsr_io_sqe *sqe)
{
    (void)ctx;
    return VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
           sqe->opcode == VSR_IO_SQE_FILES_UPDATE &&
           iow_slot_kind(sqe->user_data) == VSR_IO_SLOT_CONNECT;
}

/* An engine slot's clear, a FILES_UPDATE of -1. */
static bool clear(void *ctx, const struct vsr_io_sqe *sqe)
{
    (void)ctx;
    return VSR_IO_OWNER(sqe->user_data) == IOW_OWNER &&
           sqe->opcode == VSR_IO_SQE_FILES_UPDATE &&
           iow_slot_kind(sqe->user_data) == VSR_IO_SLOT_FILES;
}

/* The first six takeovers on every node fail with -EIO in the kernel (the
 * chained CLOSE of the raw socket is cancelled, as a real failure's is):
 * each link closes, its raw descriptor closed by the link itself, and
 * redials until a takeover succeeds; the group then commits. After every
 * replica detached, every clear of the log's and the directory's slots
 * fails too: each slot still returns to the free list at its completion,
 * the stale file staying registered until the next direct open into the
 * slot replaces it, which the replicas' RECOVER does. No descriptor
 * leaks. */
static void test_registrations(void)
{
    struct iow_group g;
    uint32_t before = open_descriptors();
    uint64_t committed;

    if (!world(3)) {
        exit(77);
    }
    for (uint32_t i = 0; i < 3; ++i) {
        iow_node_open(i);
        iow_rule(&iow.node[i], takeover, NULL, IOW_FAIL_CHAINED, -EIO, 6);
    }
    iow_mesh(3, iow_cluster(2));
    memset(&g, 0, sizeof(g));
    g.count = 3;
    for (uint32_t i = 0; i < 3; ++i) {
        g.apps[i] = iow_attach(&iow.node[i], 0, iow_cluster(2), i + 1, 3,
                               VSR_START_NEW);
    }
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(iow_rule_hits(&iow.node[i]) >= 1);
    }
    iow_group_commit(&g, 5);
    /* Stop and detach everyone with the clears failing, then RECOVER. */
    for (uint32_t i = 0; i < 3; ++i) {
        iow_rules_clear(&iow.node[i]);
        iow_rule(&iow.node[i], clear, NULL, IOW_FAIL, -EIO, 1000);
        iow_core_event(g.apps[i], VSR_EVENT_STOP, 0, 0, NULL, 0);
    }
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(iow_run_until(iow_app_stopped, g.apps[i], 20000 * IOW_MS));
        iow_detach(g.apps[i]);
    }
    iow_run_for(100 * IOW_MS);
    for (uint32_t i = 0; i < 3; ++i) {
        struct iow_node *n = &iow.node[i];

        CHECK(iow_rule_hits(n) >= 2);
        iow_replica_options(&n->apps[0], iow_cluster(2), i + 1, 3,
                            VSR_START_RECOVER, 0);
        g.apps[i] = iow_attach_with(n, 0);
    }
    CHECK(iow_run_until(iow_group_normal, &g, 20000 * IOW_MS));
    iow_group_commit(&g, 3);
    committed = committed_of(iow_group_primary(&g));
    for (uint32_t i = 0; i < 3; ++i) {
        wait_caught_up(g.apps[i], committed);
        iow_rules_clear(&iow.node[i]);
    }
    iow_group_close(&g);
    iow_close();
    CHECK(open_descriptors() == before);
}

/* -------------------------------------------------------------------------
 * Store faults
 * ---------------------------------------------------------------------- */

static bool app_failed(void *ctx)
{
    const struct iow_app *app = ctx;
    struct vsr_status core;

    vsr_io_replica_status(app->replica, &core, NULL);
    return core.failure.code != VSR_FAILURE_NONE;
}

static bool held_something(void *ctx)
{
    const struct iow_node *n = ctx;

    return n->hook.held_count > 0;
}

/* decisions/no-split-writes: a write error while the log is created fences the
 * store, the RECOVERY load completing FAILED, so the core fails (STORAGE);
 * STOP and detach still finish, the engine closes. */
static void test_creation_error(void)
{
    struct iow_node *n;
    struct iow_app *app;
    struct store_match super = {VSR_IO_SLOT_SUPER};
    struct vsr_status core;

    if (!world(1)) {
        exit(77);
    }
    iow.durability = VSR_REPLICATED;
    n = iow_node_open(0);
    iow_rule(n, store_record, &super, IOW_FAIL, -EIO, 1);
    app = iow_attach(n, 0, iow_cluster(3), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(app_failed, app, 10000 * IOW_MS));
    CHECK(iow_rule_hits(n) == 1);
    vsr_io_replica_status(app->replica, &core, NULL);
    CHECK(core.failure.code == VSR_FAILURE_STORAGE);
    iow_stop(app);
    iow_detach(app);
    iow_close_node(n);
    iow_close();
}

/* A STOP while the store holds STOREs: every record write is held (the
 * write-behind fills and STORE completions wait for it) and a client's
 * retried request loads its record (a hot LOAD, copied into a slab). The
 * stopping core waits for its STOREs, which wait for the
 * writes; once those complete, the replica reaches STOPPED and detaches:
 * every hold vsr-io.h lists ends without the core. */
static void test_stop_held(void)
{
    struct iow_node *n;
    struct iow_app *app;
    struct iow_group g;
    struct store_match write = {VSR_IO_SLOT_WRITE};
    struct vsr_io_store_status store;

    if (!world(1)) {
        exit(77);
    }
    iow.durability = VSR_REPLICATED;
    iow.store.write_behind_bytes = 2 * (uint64_t)iow.block_bytes;
    n = iow_node_open(0);
    app = iow_attach(n, 0, iow_cluster(4), 1, 1, VSR_START_NEW);
    CHECK(iow_run_until(iow_app_normal, app, 10000 * IOW_MS));
    memset(&g, 0, sizeof(g));
    g.count = 1;
    g.apps[0] = app;
    iow_group_commit(&g, 4);
    iow_rule(n, store_record, &write, IOW_HOLD, 0, 100000);
    for (uint64_t c = 1; c <= 4; ++c) {
        (void)iow_request(app, 20 + c, 1);
    }
    /* The retry of a known client's last request: its record is loaded. */
    (void)iow_request(app, 1, iow_last_number(1));
    CHECK(iow_run_until(held_something, n, 5000 * IOW_MS));
    iow_run_for(200 * IOW_MS);
    vsr_io_replica_status(app->replica, NULL, &store);
    CHECK(store.unwritten_bytes > 0);
    iow_core_event(app, VSR_EVENT_STOP, 0, 0, NULL, 0);
    iow_run_for(200 * IOW_MS);
    CHECK(vsr_io_detach(app->replica) == VSR_EBUSY);
    iow_rules_clear(n);
    iow_release_held(n);
    CHECK(iow_run_until(iow_app_stopped, app, 10000 * IOW_MS));
    iow_detach(app);
    iow_close_node(n);
    iow_close();
}

/* -------------------------------------------------------------------------
 * Loopback TCP listeners
 * ---------------------------------------------------------------------- */

/* The dial timeout and capped dial backoff from io/link.md, plus time
 * for one loopback CONNECT/HELLO exchange and the real-ring driver. No
 * listener retry allowance. */
#define TCP_DIAL_NS (200 * IOW_MS)
#define TCP_BACKOFF_NS (10 * IOW_MS)
#define TCP_MARGIN_NS (100 * IOW_MS)
#define TCP_LINK_BOUND_NS (TCP_DIAL_NS + (TCP_BACKOFF_NS << 4) + TCP_MARGIN_NS)

/* Reserve an ephemeral address until the engines are ready to drive. */
static int tcp_reserve(struct vsr_io_address *out)
{
    struct sockaddr_in addr = {.sin_family = AF_INET,
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

    CHECK(fd >= 0);
    CHECK(bind(fd, (const struct sockaddr *)&addr, len) == 0);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    CHECK(len == sizeof(addr) && addr.sin_port != 0);
    *out = (struct vsr_io_address){.length = sizeof(addr)};
    memcpy(&out->sockaddr, &addr, len);
    return fd;
}

static struct iow_node *tcp_open(uint32_t index, bool listen)
{
    struct vsr_io_options options = iow_engine_options(&iow.node[index]);

    options.listen_count = listen ? 1u : 0u;
    options.dial_timeout_ns = TCP_DIAL_NS;
    options.connect_backoff_ns = TCP_BACKOFF_NS;
    return iow_node_open_with(index, &options);
}

static struct vsr_io_node_status tcp_status(uint32_t endpoint)
{
    struct vsr_io_node_status status;

    CHECK(endpoint < 2);
    CHECK(vsr_io_node_status(iow.node[endpoint].io, 2u - endpoint, &status) ==
          VSR_OK);
    return status;
}

/* Positive errno, if any, from the listener. Never a fatal failure. */
static int32_t tcp_waiting(const struct iow_node *node)
{
    struct vsr_io_stats stats;

    vsr_io_get_stats(node->io, &stats);
    CHECK(stats.failure == 0);
    return stats.waiting;
}

static bool tcp_linked(void *ctx)
{
    uint64_t *linked = ctx;
    int32_t waiting = tcp_waiting(&iow.node[0]);
    bool both = true;

    if (waiting != 0) {
        fprintf(stderr, "  listener waiting: %d (%s)\n", waiting,
                strerror(waiting));
    }
    CHECK(waiting == 0);
    for (uint32_t i = 0; i < 2; ++i) {
        struct vsr_io_node_status status = tcp_status(i);

        if (status.state == VSR_IO_NODE_LINKED) {
            CHECK(status.links == 1);
            if (linked[i] == 0) {
                linked[i] = iow_now();
            }
        } else {
            both = false;
        }
    }
    return both;
}

static void tcp_dial(struct iow_node *peer)
{
    /* The listener has no demand for the peer, and the peer has no
     * listener. The link can only be inbound at node 1. */
    pure_executor_arm(&peer->pure);
    CHECK(vsr_io_authorize(peer->io, iow_cluster(1), 1, 1) == VSR_OK);
    pure_executor_disarm(&peer->pure);
}

static bool tcp_peer_eof(void *ctx)
{
    struct vsr_io_node_status status = tcp_status(1);

    (void)ctx;
    /* The established peer reports EPIPE on a zero-byte RECV. */
    return status.state == VSR_IO_NODE_UNLINKED && status.last_error == -EPIPE;
}

/* Observe, don't fault: even a shortage with no waiting errno must not
 * cause the replacement listener to submit another setup chain. */
static bool count_binds(void *ctx, const struct vsr_io_sqe *sqe)
{
    uint32_t *binds = ctx;

    if (sqe->opcode == VSR_IO_SQE_BIND) {
        (*binds)++;
    }
    return false;
}

static void test_tcp_listener_restart(void)
{
    struct iow_node *listener, *peer;
    uint64_t linked[2] = {0};
    uint64_t start;
    uint32_t binds = 0;
    int fd;

    if (!world(2)) {
        exit(77);
    }
    fd = tcp_reserve(&iow.node[0].address);
    listener = tcp_open(0, true);
    peer = tcp_open(1, false);
    CHECK(close(fd) == 0);
    tcp_dial(peer);
    CHECK(iow_run_until(tcp_linked, linked, TCP_LINK_BOUND_NS));

    /* Active close from the listening port. Let the peer consume the FIN
     * before closing its engine too, so both sockets and rings are gone
     * and the peer cannot keep the old connection in CLOSE_WAIT. */
    iow_close_io(listener);
    CHECK(iow_run_until(tcp_peer_eof, NULL, TCP_LINK_BOUND_NS));
    iow_close_node(listener);
    iow_close_node(peer);

    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    CHECK(bind(fd, (const struct sockaddr *)&iow.node[0].address.sockaddr,
               (socklen_t)iow.node[0].address.length) == -1);
    CHECK(errno == EADDRINUSE);
    CHECK(close(fd) == 0);

    listener = tcp_open(0, true);
    peer = tcp_open(1, false);
    iow_rule(listener, count_binds, &binds, IOW_FAIL, 0, 1);
    memset(linked, 0, sizeof(linked));
    start = iow_now();
    tcp_dial(peer);
    iow_iterate(listener);
    CHECK(binds == 1); /* Even the first prepare must try to bind. */
    CHECK(iow_run_until(tcp_linked, linked, TCP_LINK_BOUND_NS));
    CHECK(binds == 1); /* No retry while establishing the link. */
    printf("  relink: listener %" PRIu64 " us, dialer %" PRIu64
           " us (bound %" PRIu64 " us)\n",
           (linked[0] - start) / 1000, (linked[1] - start) / 1000,
           TCP_LINK_BOUND_NS / 1000);
    CHECK(linked[0] - start <= TCP_LINK_BOUND_NS);
    CHECK(linked[1] - start <= TCP_LINK_BOUND_NS);
    iow_close_node(listener);
    iow_close_node(peer);
    iow_close();
}

static bool tcp_listener_conflict(void *ctx)
{
    const struct iow_node *contender = ctx;
    int32_t waiting = tcp_waiting(contender);

    CHECK(waiting == 0 || waiting == EADDRINUSE);
    return waiting == EADDRINUSE;
}

static void test_tcp_listener_exclusion(void)
{
    struct iow_node *first, *peer, *second;
    uint64_t linked[2] = {0};
    int fd;

    if (!world(3)) {
        exit(77);
    }
    fd = tcp_reserve(&iow.node[0].address);
    iow.node[2].address = iow.node[0].address;
    first = tcp_open(0, true);
    peer = tcp_open(1, false);
    CHECK(close(fd) == 0);
    tcp_dial(peer);
    CHECK(iow_run_until(tcp_linked, linked, TCP_LINK_BOUND_NS));

    /* The first engine has accepted a link and stays live while a second
     * tries the same SO_REUSEADDR setup on exactly the same address. */
    second = tcp_open(2, true);
    CHECK(iow_run_until(tcp_listener_conflict, second, TCP_LINK_BOUND_NS));
    CHECK(tcp_linked(linked));
    printf("  competing listener waiting: %d (%s), failure: 0\n", EADDRINUSE,
           strerror(EADDRINUSE));
    iow_close_node(second);
    iow_close_node(first);
    iow_close_node(peer);
    iow_close();
}

int main(int argc, char **argv)
{
    const char *only = getenv("IOW_TEST");
    const char *seed_env = getenv("IOW_SEED");

    (void)argc;
    (void)argv;
    if (seed_env != NULL) {
        seed_base = strtoull(seed_env, NULL, 10);
    }
#define RUN(test)                                                              \
    do {                                                                       \
        if (only == NULL || strcmp(only, #test) == 0) {                        \
            test();                                                            \
            printf("%s: ok\n", #test);                                         \
        }                                                                      \
    } while (0)
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(test_group_faults);
    RUN(test_write_errors);
    RUN(test_registrations);
    RUN(test_creation_error);
    RUN(test_stop_held);
    RUN(test_tcp_listener_restart);
    RUN(test_tcp_listener_exclusion);
#undef RUN
    return 0;
}
