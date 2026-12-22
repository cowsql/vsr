#include "config.h"

#define _GNU_SOURCE 1

#include "io/tcp.h"
#include "lib/check.h"
#include "vsr-sim.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * The simulated world (docs/design/sim.md): the clock
 * and its faults, advance ordering and its -1 return, reproducibility of a
 * fault-heavy scenario across two worlds with one seed, partition resets
 * and retransmission, TCP zero-copy send release at ACKs, the crash model
 * over blocks and names
 * (decisions/sim-crash-loses-names), the disk faults of one node and by kind,
 * hangs, failed flushes, directory operations, inspection, the
 * lifetime rules of decisions/executor-close-and-unregister (CLOSE never
 * completes pending records, ring unregistration under a pending receive),
 * and the two aborts the world promises: an ownership violation and a stale
 * executor handle, each run in a forked child that must die of SIGABRT.
 */

#define MS UINT64_C(1000000)
#define BLOCK UINT64_C(4096)
#define PORT 7u

static uint64_t seed = 1;

/* ------------------------------------------------------------------------
 * Helpers over the executor
 * --------------------------------------------------------------------- */

static struct vsr_sim *make_world(uint64_t world_seed, uint32_t nodes,
                                  const struct vsr_sim_faults *faults)
{
    struct vsr_sim_options options;
    struct vsr_sim *sim = NULL;

    memset(&options, 0, sizeof(options));
    options.seed = world_seed;
    options.nodes = nodes;
    options.block_bytes = BLOCK;
    options.file_slots = 8;
    options.buffer_regions = 4;
    if (faults != NULL) {
        options.faults = *faults;
    }
    CHECK(vsr_sim_create(&options, &sim) == 0);
    CHECK(sim != NULL);
    return sim;
}

static struct vsr_io_sqe make_sqe(uint8_t opcode, int32_t fd,
                                  uint64_t user_data)
{
    struct vsr_io_sqe sqe;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = opcode;
    sqe.fd = fd;
    sqe.user_data = user_data;
    return sqe;
}

static void submit(struct vsr_io_executor ex, const struct vsr_io_sqe *sqes,
                   uint32_t count)
{
    CHECK(ex.ops->submit_and_wait(ex.ctx, sqes, count, NULL, 0, 0, 0) == 0);
}

static uint32_t reap(struct vsr_io_executor ex, struct vsr_io_cqe *cqes,
                     uint32_t capacity)
{
    return ex.ops->reap(ex.ctx, cqes, capacity);
}

/* The node's next completion, advancing the world until one exists. */
static struct vsr_io_cqe wait_one(struct vsr_sim *sim,
                                  struct vsr_io_executor ex)
{
    struct vsr_io_cqe cqe;

    for (;;) {
        if (reap(ex, &cqe, 1) == 1) {
            return cqe;
        }
        CHECK(vsr_sim_advance(sim) >= 0);
    }
}

static struct vsr_io_cqe run(struct vsr_sim *sim, struct vsr_io_executor ex,
                             const struct vsr_io_sqe *sqe)
{
    submit(ex, sqe, 1);
    return wait_one(sim, ex);
}

/* Advances until nothing is pending anywhere; returns the count of
 * advances that delivered something. */
static uint32_t settle(struct vsr_sim *sim)
{
    uint32_t delivered = 0;

    for (;;) {
        int result = vsr_sim_advance(sim);

        if (result < 0) {
            return delivered;
        }
        if (result > 0) {
            ++delivered;
        }
    }
}

static int open_socket(struct vsr_sim *sim, struct vsr_io_executor ex)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_SOCKET, -1, 0x50);
    struct vsr_io_cqe cqe;

    sqe.length = AF_INET;
    sqe.op_flags = SOCK_STREAM;
    cqe = run(sim, ex, &sqe);
    CHECK(cqe.result >= 0);
    return cqe.result;
}

static int listen_on(struct vsr_sim *sim, struct vsr_io_executor ex,
                     uint32_t node, uint16_t port)
{
    int fd = open_socket(sim, ex);
    struct vsr_io_address address = vsr_sim_address(sim, node, port);
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_BIND, fd, 0x51);

    sqe.addr = &address.sockaddr;
    sqe.length = address.length;
    CHECK(run(sim, ex, &sqe).result == 0);
    sqe = make_sqe(VSR_IO_SQE_LISTEN, fd, 0x52);
    sqe.length = 16;
    CHECK(run(sim, ex, &sqe).result == 0);
    return fd;
}

/* Connects a fresh socket of `ex` to node/port and returns the descriptor
 * with the CONNECT result in *result. */
static int connect_to(struct vsr_sim *sim, struct vsr_io_executor ex,
                      uint32_t node, uint16_t port, int32_t *result)
{
    int fd = open_socket(sim, ex);
    struct vsr_io_address address = vsr_sim_address(sim, node, port);
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_CONNECT, fd, 0x53);

    sqe.addr = &address.sockaddr;
    sqe.length = address.length;
    *result = run(sim, ex, &sqe).result;
    return fd;
}

/* One connection from node `client` to the listener on node `server`. */
static void connect_pair(struct vsr_sim *sim, struct vsr_io_executor client,
                         struct vsr_io_executor server, int listener,
                         uint32_t server_node, int *client_fd, int *server_fd)
{
    struct vsr_io_sqe accept = make_sqe(VSR_IO_SQE_ACCEPT, listener, 0xAC);
    struct vsr_io_cqe cqe;
    int32_t result = -1;

    submit(server, &accept, 1);
    *client_fd = connect_to(sim, client, server_node, PORT, &result);
    CHECK(result == 0);
    cqe = wait_one(sim, server);
    CHECK(cqe.user_data == 0xAC && cqe.result >= 0);
    *server_fd = cqe.result;
}

static int32_t send_bytes(struct vsr_sim *sim, struct vsr_io_executor ex,
                          int fd, const void *bytes, uint32_t length)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_SEND, fd, 0x54);
    struct vsr_io_cqe cqe;

    sqe.addr = bytes;
    sqe.length = length;
    cqe = run(sim, ex, &sqe);
    CHECK(cqe.user_data == sqe.user_data && cqe.flags == 0);
    return cqe.result;
}

static int32_t recv_bytes(struct vsr_sim *sim, struct vsr_io_executor ex,
                          int fd, void *bytes, uint32_t length)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_RECV, fd, 0x55);

    sqe.addr = bytes;
    sqe.length = length;
    return run(sim, ex, &sqe).result;
}

static int32_t close_fd(struct vsr_sim *sim, struct vsr_io_executor ex, int fd)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_CLOSE, fd, 0x56);

    return run(sim, ex, &sqe).result;
}

static int32_t open_at(struct vsr_sim *sim, struct vsr_io_executor ex, int dir,
                       const char *path, uint32_t flags)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_OPENAT, dir, 0x57);

    sqe.addr = path;
    sqe.op_flags = flags;
    sqe.length = 0644;
    return run(sim, ex, &sqe).result;
}

static int32_t write_at(struct vsr_sim *sim, struct vsr_io_executor ex, int fd,
                        uint64_t offset, const void *bytes, uint32_t length)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_WRITE, fd, 0x58);

    sqe.offset = offset;
    sqe.addr = bytes;
    sqe.length = length;
    return run(sim, ex, &sqe).result;
}

static int32_t read_at(struct vsr_sim *sim, struct vsr_io_executor ex, int fd,
                       uint64_t offset, void *bytes, uint32_t length)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_READ, fd, 0x59);

    sqe.offset = offset;
    sqe.addr = bytes;
    sqe.length = length;
    return run(sim, ex, &sqe).result;
}

static int32_t fsync_fd(struct vsr_sim *sim, struct vsr_io_executor ex, int fd)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_FSYNC, fd, 0x5A);

    return run(sim, ex, &sqe).result;
}

/* Makes the name changes completed so far in the directory durable. */
static void fsync_dir(struct vsr_sim *sim, struct vsr_io_executor ex,
                      const char *path)
{
    int fd = open_at(sim, ex, VSR_SIM_ROOT, path, O_RDONLY | O_DIRECTORY);

    CHECK(fd >= 0);
    CHECK(fsync_fd(sim, ex, fd) == 0);
    CHECK(close_fd(sim, ex, fd) == 0);
}

static int32_t mkdir_at(struct vsr_sim *sim, struct vsr_io_executor ex,
                        const char *path)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_MKDIRAT, VSR_SIM_ROOT, 0x5B);

    sqe.addr = path;
    sqe.length = 0755;
    return run(sim, ex, &sqe).result;
}

static int32_t rename_at(struct vsr_sim *sim, struct vsr_io_executor ex,
                         const char *from, const char *to)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_RENAMEAT, VSR_SIM_ROOT, 0x5C);

    sqe.addr = from;
    sqe.addr2 = to;
    return run(sim, ex, &sqe).result;
}

static int32_t unlink_at(struct vsr_sim *sim, struct vsr_io_executor ex,
                         const char *path, uint32_t flags)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_UNLINKAT, VSR_SIM_ROOT, 0x5D);

    sqe.addr = path;
    sqe.op_flags = flags;
    return run(sim, ex, &sqe).result;
}

static int32_t statx_at(struct vsr_sim *sim, struct vsr_io_executor ex, int dir,
                        const char *path, uint32_t flags, struct statx *out)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_STATX, dir, 0x5E);

    sqe.addr = path;
    sqe.addr2 = out;
    sqe.op_flags = flags;
    sqe.length = STATX_BASIC_STATS;
    return run(sim, ex, &sqe).result;
}

static struct vsr_io_sqe list_sqe(const char *path, uint64_t *buffer,
                                  uint32_t length)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_GETDENTS, VSR_SIM_ROOT, 0x60);

    sqe.addr = path;
    sqe.addr2 = buffer;
    sqe.length = length;
    return sqe;
}

/* Whether `size` bytes of entries are exactly the names in `expected`, in
 * any order. Each name there has a space after it. */
static bool listed(const uint64_t *buffer, int32_t size, const char *expected)
{
    const unsigned char *bytes = (const unsigned char *)buffer;
    const size_t header = offsetof(struct vsr_io_dirent, name);
    size_t total = 0;

    CHECK(size >= 0);
    for (int32_t at = 0; at < size;) {
        struct vsr_io_dirent entry;
        char name[VSR_SIM_NAME_BYTES + 1];
        const char *found;

        memcpy(&entry, bytes + at, header);
        CHECK(entry.length > header && entry.length <= size - at);
        (void)snprintf(name, sizeof(name), "%s ",
                       (const char *)bytes + at + header);
        found = strstr(expected, name);
        if (found == NULL || (found != expected && found[-1] != ' ')) {
            return false;
        }
        total += strlen(name);
        at += entry.length;
    }
    return total == strlen(expected);
}

/* Lists the directory in one record. */
static bool lists(struct vsr_sim *sim, struct vsr_io_executor ex,
                  const char *path, const char *expected)
{
    uint64_t buffer[64];
    struct vsr_io_sqe sqe = list_sqe(path, buffer, sizeof(buffer));

    return listed(buffer, run(sim, ex, &sqe).result, expected);
}

static int32_t timeout_ns(struct vsr_sim *sim, struct vsr_io_executor ex,
                          uint64_t ns)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 0x5F);

    sqe.offset = ns;
    return run(sim, ex, &sqe).result;
}

static void fill(unsigned char *bytes, size_t size, unsigned char value)
{
    memset(bytes, value, size);
}

static bool all_bytes(const unsigned char *bytes, size_t size,
                      unsigned char value)
{
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i] != value) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------
 * Error vocabulary (decisions/sim-errors-and-advance)
 * --------------------------------------------------------------------- */

static void test_errors(void)
{
    struct vsr_sim_options options;
    struct vsr_sim *sim = NULL;
    uint64_t size = 0;
    uint32_t count = 0;
    char name[VSR_SIM_NAME_BYTES];
    struct vsr_io_executor ex;

    memset(&options, 0, sizeof(options));
    options.nodes = 1;
    CHECK(vsr_sim_create(&options, NULL) == -EINVAL);
    CHECK(vsr_sim_create(NULL, &sim) == -EINVAL && sim == NULL);
    options.nodes = 0;
    CHECK(vsr_sim_create(&options, &sim) == -EINVAL && sim == NULL);
    options.nodes = 1;
    options.block_bytes = 1000;
    CHECK(vsr_sim_create(&options, &sim) == -EINVAL);
    options.block_bytes = 0;
    options.faults.network.drop_ppm = 1000001;
    CHECK(vsr_sim_create(&options, &sim) == -EINVAL);
    options.faults.network.drop_ppm = 0;
    options.faults.disk.latency_min_ns = 2;
    options.faults.disk.latency_max_ns = 1;
    CHECK(vsr_sim_create(&options, &sim) == -EINVAL);
    options.faults.disk.latency_min_ns = 0;
    CHECK(vsr_sim_create(&options, &sim) == 0 && sim != NULL);

    /* Node bounds and the restart of a live node. */
    CHECK(vsr_sim_executor(sim, 1).ops == NULL);
    CHECK(vsr_sim_restart(sim, 0).ops == NULL);
    CHECK(vsr_sim_restart(sim, 1).ops == NULL);
    CHECK(vsr_sim_alive(sim, 0) == 1 && vsr_sim_alive(sim, 1) == 0);
    CHECK(vsr_sim_ready(sim, 1) == 0 && vsr_sim_inflight(sim, 1) == 0);
    CHECK(vsr_sim_address(sim, 1, PORT).length == 0);
    vsr_sim_crash(sim, 1); /* No-op. */
    vsr_sim_partition(sim, 0, 1, 1);
    vsr_sim_reset(sim, 0, 1);

    /* Inspection: bad node or argument, missing path, wrong kind. */
    CHECK(vsr_sim_file_size(sim, 1, "f", &size) == -EINVAL);
    CHECK(vsr_sim_file_size(sim, 0, NULL, &size) == -EINVAL);
    CHECK(vsr_sim_file_size(sim, 0, "f", NULL) == -EINVAL);
    CHECK(vsr_sim_file_size(sim, 0, "f", &size) == -ENOENT);
    CHECK(vsr_sim_file_size(sim, 0, "", &size) == -ENOENT);
    CHECK(vsr_sim_file_size(sim, 0, ".", &size) == -EISDIR);
    CHECK(vsr_sim_file_read(sim, 0, "f", 0, name, 1, NULL) == -EINVAL);
    CHECK(vsr_sim_file_corrupt(sim, 0, "f", 0, 1) == -ENOENT);
    CHECK(vsr_sim_dir_count(sim, 0, ".", NULL) == -EINVAL);
    CHECK(vsr_sim_dir_count(sim, 0, ".", &count) == 0 && count == 0);
    CHECK(vsr_sim_dir_count(sim, 0, "d", &count) == -ENOENT);
    CHECK(vsr_sim_dir_entry(sim, 0, ".", 0, NULL, 1, NULL) == -EINVAL);
    CHECK(vsr_sim_dir_entry(sim, 0, ".", 0, name, sizeof(name), NULL) ==
          -ENOENT);
    ex = vsr_sim_executor(sim, 0);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "file", O_CREAT | O_RDWR) >= 0);
    CHECK(vsr_sim_dir_count(sim, 0, "file", &count) == -ENOTDIR);
    CHECK(vsr_sim_dir_entry(sim, 0, "file", 0, name, sizeof(name), NULL) ==
          -ENOTDIR);
    CHECK(vsr_sim_dir_entry(sim, 0, ".", 0, name, 2, NULL) == -EINVAL);
    CHECK(vsr_sim_dir_entry(sim, 0, ".", 0, name, 5, &size) == 0);
    CHECK(strcmp(name, "file") == 0 && size == 0);
    CHECK(vsr_sim_file_size(sim, 0, "file/x", &size) == -ENOTDIR);
    CHECK(vsr_sim_random_below(sim, 0) == 0);
    for (uint32_t i = 0; i < 64; ++i) {
        CHECK(vsr_sim_random_below(sim, 10) < 10);
    }
    vsr_sim_destroy(sim);
    vsr_sim_destroy(NULL);
}

/* ------------------------------------------------------------------------
 * Clock
 * --------------------------------------------------------------------- */

static void test_clock(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex[3];
    uint64_t offsets[3];
    uint64_t before;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;

    memset(&faults, 0, sizeof(faults));
    faults.clock.offset_max_ns = 1000 * MS;
    faults.clock.jitter_max_ns = 5 * MS;
    sim = make_world(seed, 3, &faults);
    CHECK(vsr_sim_now(sim) == 0);
    for (uint32_t i = 0; i < 3; ++i) {
        ex[i] = vsr_sim_executor(sim, i);
        CHECK(ex[i].ops != NULL);
        offsets[i] = ex[i].ops->now(ex[i].ctx);
        CHECK(offsets[i] <= 1000 * MS);
        CHECK(vsr_sim_ready(sim, i) == 1); /* Never waited. */
    }

    /* A relative timer fires late by at most the jitter, in node time. */
    before = ex[0].ops->now(ex[0].ctx);
    sqe = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 1);
    sqe.offset = 10 * MS;
    CHECK(ex[0].ops->submit_and_wait(ex[0].ctx, &sqe, 1, NULL, 1, 0,
                                     VSR_NO_DEADLINE) == 0);
    CHECK(vsr_sim_ready(sim, 0) == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 1);
    CHECK(vsr_sim_advance(sim) == 0); /* Moves the clock. */
    CHECK(vsr_sim_now(sim) >= 10 * MS && vsr_sim_now(sim) <= 15 * MS);
    CHECK(vsr_sim_advance(sim) == 1); /* Delivers the timer. */
    CHECK(vsr_sim_ready(sim, 0) == 1);
    CHECK(vsr_sim_inflight(sim, 0) == 0);
    CHECK(reap(ex[0], &cqe, 1) == 1);
    CHECK(cqe.user_data == 1 && cqe.result == -ETIME && cqe.flags == 0);
    CHECK(ex[0].ops->now(ex[0].ctx) >= before + 10 * MS);
    /* Every node's clock moved by the same amount. */
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(ex[i].ops->now(ex[i].ctx) == offsets[i] + vsr_sim_now(sim));
    }

    /* An absolute timer in the node's clock. */
    before = ex[1].ops->now(ex[1].ctx);
    sqe = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 2);
    sqe.offset = before + 20 * MS;
    sqe.op_flags = VSR_IO_TIMEOUT_ABSOLUTE;
    cqe = run(sim, ex[1], &sqe);
    CHECK(cqe.result == -ETIME);
    CHECK(ex[1].ops->now(ex[1].ctx) >= before + 20 * MS);
    CHECK(ex[1].ops->now(ex[1].ctx) <= before + 25 * MS);
    /* Already due: fires at the next advance. */
    sqe.offset = 1;
    CHECK(run(sim, ex[1], &sqe).result == -ETIME);

    /* Waits: a deadline moves the clock; min_wait batches; wake. */
    before = vsr_sim_now(sim);
    CHECK(ex[2].ops->submit_and_wait(ex[2].ctx, NULL, 0, NULL, 1, 0,
                                     ex[2].ops->now(ex[2].ctx) + 7 * MS) == 0);
    CHECK(vsr_sim_ready(sim, 2) == 0);
    CHECK(vsr_sim_advance(sim) == 0);
    CHECK(vsr_sim_now(sim) == before + 7 * MS);
    CHECK(vsr_sim_ready(sim, 2) == 1);
    sqe = make_sqe(VSR_IO_SQE_NOP, -1, 3);
    before = vsr_sim_now(sim);
    CHECK(ex[2].ops->submit_and_wait(ex[2].ctx, &sqe, 1, NULL, 2, 3 * MS,
                                     VSR_NO_DEADLINE) == 0);
    CHECK(vsr_sim_ready(sim, 2) == 0); /* One of two, min_wait not over. */
    CHECK(vsr_sim_advance(sim) == 0);
    CHECK(vsr_sim_now(sim) == before + 3 * MS);
    CHECK(vsr_sim_ready(sim, 2) == 1);
    CHECK(reap(ex[2], &cqe, 1) == 1 && cqe.user_data == 3 && cqe.result == 0);
    CHECK(ex[2].ops->submit_and_wait(ex[2].ctx, NULL, 0, NULL, 1, 0,
                                     VSR_NO_DEADLINE) == 0);
    CHECK(vsr_sim_ready(sim, 2) == 0);
    CHECK(vsr_sim_advance(sim) == -1);
    ex[2].ops->wake(ex[2].ctx);
    CHECK(vsr_sim_ready(sim, 2) == 1);
    CHECK(reap(ex[2], &cqe, 1) == 0); /* Consumes the wake. */
    CHECK(vsr_sim_ready(sim, 2) == 0);

    /* random fills from the generator. */
    {
        unsigned char bytes[13];
        unsigned char zeros[13];

        memset(bytes, 0, sizeof(bytes));
        memset(zeros, 0, sizeof(zeros));
        ex[0].ops->random(ex[0].ctx, bytes, sizeof(bytes));
        CHECK(memcmp(bytes, zeros, sizeof(bytes)) != 0);
    }
    vsr_sim_destroy(sim);
}

/* ------------------------------------------------------------------------
 * Advance: (due, sequence) order, counts, and the -1 return
 * --------------------------------------------------------------------- */

static void test_advance(void)
{
    struct vsr_sim *sim = make_world(seed, 2, NULL);
    struct vsr_io_executor ex0 = vsr_sim_executor(sim, 0);
    struct vsr_io_executor ex1 = vsr_sim_executor(sim, 1);
    struct vsr_io_sqe sqes[4];
    struct vsr_io_cqe cqes[4];
    uint64_t target;

    /* Four timers: 30, 10, 10, 20 ms on node 0; 15 ms on node 1. */
    sqes[0] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 1);
    sqes[0].offset = 30 * MS;
    sqes[1] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 2);
    sqes[1].offset = 10 * MS;
    sqes[2] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 3);
    sqes[2].offset = 10 * MS;
    sqes[3] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 4);
    sqes[3].offset = 20 * MS;
    submit(ex0, sqes, 4);
    sqes[0] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 5);
    sqes[0].offset = 15 * MS;
    submit(ex1, sqes, 1);
    CHECK(vsr_sim_inflight(sim, 0) == 4 && vsr_sim_inflight(sim, 1) == 1);

    CHECK(vsr_sim_advance(sim) == 0 && vsr_sim_now(sim) == 10 * MS);
    CHECK(vsr_sim_advance(sim) == 2); /* Both 10 ms timers, in order. */
    CHECK(reap(ex0, cqes, 4) == 2);
    CHECK(cqes[0].user_data == 2 && cqes[1].user_data == 3);
    CHECK(cqes[0].result == -ETIME && cqes[1].result == -ETIME);
    CHECK(vsr_sim_advance(sim) == 0 && vsr_sim_now(sim) == 15 * MS);
    CHECK(vsr_sim_advance(sim) == 1);
    CHECK(reap(ex1, cqes, 4) == 1 && cqes[0].user_data == 5);
    CHECK(reap(ex0, cqes, 4) == 0);
    CHECK(vsr_sim_advance(sim) == 0 && vsr_sim_now(sim) == 20 * MS);
    CHECK(vsr_sim_advance(sim) == 1);
    CHECK(reap(ex0, cqes, 4) == 1 && cqes[0].user_data == 4);
    CHECK(vsr_sim_advance(sim) == 0 && vsr_sim_now(sim) == 30 * MS);
    CHECK(vsr_sim_advance(sim) == 1);
    CHECK(reap(ex0, cqes, 4) == 1 && cqes[0].user_data == 1);
    CHECK(vsr_sim_advance(sim) == -1 && vsr_sim_now(sim) == 30 * MS);

    /* A cancelled one-hour timer is not pending: advance returns -1 at
     * once and the clock does not move. */
    sqes[0] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 6);
    sqes[0].offset = 3600 * (1000 * MS);
    submit(ex0, sqes, 1);
    sqes[0] = make_sqe(VSR_IO_SQE_CANCEL, -1, 7);
    sqes[0].offset = 6;
    submit(ex0, sqes, 1);
    CHECK(reap(ex0, cqes, 4) == 2);
    CHECK(cqes[0].user_data == 6 && cqes[0].result == -ECANCELED);
    CHECK(cqes[1].user_data == 7 && cqes[1].result == 0);
    CHECK(vsr_sim_advance(sim) == -1 && vsr_sim_now(sim) == 30 * MS);
    /* Cancelling again: nothing to cancel. */
    submit(ex0, sqes, 1);
    CHECK(reap(ex0, cqes, 4) == 1 && cqes[0].result == -ENOENT);

    /* A timer superseded by TIMEOUT_UPDATE fires at the new time only. */
    sqes[0] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 8);
    sqes[0].offset = 3600 * (1000 * MS);
    submit(ex0, sqes, 1);
    target = 8;
    sqes[0] = make_sqe(VSR_IO_SQE_TIMEOUT_UPDATE, -1, 9);
    sqes[0].addr2 = &target;
    sqes[0].offset = 5 * MS;
    submit(ex0, sqes, 1);
    CHECK(reap(ex0, cqes, 4) == 1 && cqes[0].user_data == 9 &&
          cqes[0].result == 0);
    CHECK(vsr_sim_advance(sim) == 0 && vsr_sim_now(sim) == 35 * MS);
    CHECK(vsr_sim_advance(sim) == 1);
    CHECK(reap(ex0, cqes, 4) == 1 && cqes[0].user_data == 8 &&
          cqes[0].result == -ETIME);
    CHECK(vsr_sim_advance(sim) == -1 && vsr_sim_now(sim) == 35 * MS);
    target = 42;
    submit(ex0, sqes, 1);
    CHECK(reap(ex0, cqes, 4) == 1 && cqes[0].result == -ENOENT);

    /* A crashed node's timer is not pending either. */
    sqes[0] = make_sqe(VSR_IO_SQE_TIMEOUT, -1, 10);
    sqes[0].offset = 3600 * (1000 * MS);
    submit(ex1, sqes, 1);
    vsr_sim_crash(sim, 1);
    CHECK(vsr_sim_advance(sim) == -1 && vsr_sim_now(sim) == 35 * MS);
    CHECK(vsr_sim_inflight(sim, 1) == 0);
    ex1 = vsr_sim_restart(sim, 1);
    CHECK(ex1.ops != NULL);
    CHECK(timeout_ns(sim, ex1, 1 * MS) == -ETIME);
    CHECK(vsr_sim_now(sim) == 36 * MS);
    vsr_sim_destroy(sim);
}

/* ------------------------------------------------------------------------
 * Partitions
 * --------------------------------------------------------------------- */

static void test_partitions(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex0;
    struct vsr_io_executor ex1;
    int listener;
    int client;
    int server;
    int32_t result;
    unsigned char bytes[64];
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;
    uint64_t before;

    memset(&faults, 0, sizeof(faults));
    faults.network.delay_min_ns = 1 * MS;
    faults.network.delay_max_ns = 2 * MS;
    faults.network.stall_reset_ns = 50 * MS;
    faults.network.connect_timeout_ns = 100 * MS;
    sim = make_world(seed, 3, &faults);
    ex0 = vsr_sim_executor(sim, 0);
    ex1 = vsr_sim_executor(sim, 1);
    listener = listen_on(sim, ex1, 1, PORT);
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);

    /* Bytes flow with the configured delay. */
    before = vsr_sim_now(sim);
    CHECK(send_bytes(sim, ex0, client, "hello", 5) == 5);
    CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 5);
    CHECK(memcmp(bytes, "hello", 5) == 0);
    CHECK(vsr_sim_now(sim) >= before + 1 * MS);
    CHECK(vsr_sim_now(sim) <= before + 2 * MS);

    /* A partition stalls the connection, then resets it. */
    vsr_sim_partition(sim, 0, 1, 1);
    CHECK(send_bytes(sim, ex0, client, "lost", 4) == 4);
    before = vsr_sim_now(sim);
    sqe = make_sqe(VSR_IO_SQE_RECV, server, 0x60);
    sqe.addr = bytes;
    sqe.length = sizeof(bytes);
    cqe = run(sim, ex1, &sqe);
    CHECK(cqe.result == -ECONNRESET);
    CHECK(vsr_sim_now(sim) == before + 50 * MS);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == -ECONNRESET);
    CHECK(send_bytes(sim, ex0, client, "x", 1) == -ECONNRESET);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, server) == 0);

    /* Across the partition a connect is unreachable after the timeout. */
    before = vsr_sim_now(sim);
    client = connect_to(sim, ex0, 1, PORT, &result);
    CHECK(result == -EHOSTUNREACH);
    CHECK(vsr_sim_now(sim) == before + 100 * MS);
    CHECK(close_fd(sim, ex0, client) == 0);
    /* A host that does not exist is unreachable as well. */
    before = vsr_sim_now(sim);
    client = connect_to(sim, ex0, 2, PORT, &result);
    CHECK(result == -ECONNREFUSED); /* Node 2 is up, nothing listens. */
    CHECK(vsr_sim_now(sim) == before);
    CHECK(close_fd(sim, ex0, client) == 0);
    vsr_sim_crash(sim, 2);
    client = connect_to(sim, ex0, 2, PORT, &result);
    CHECK(result == -EHOSTUNREACH);
    CHECK(vsr_sim_now(sim) == before + 100 * MS);
    CHECK(close_fd(sim, ex0, client) == 0);

    /* Healed: refused where nothing listens, accepted where it does. */
    vsr_sim_partition(sim, 0, 1, 0);
    client = connect_to(sim, ex0, 1, PORT + 1, &result);
    CHECK(result == -ECONNREFUSED);
    CHECK(close_fd(sim, ex0, client) == 0);
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);
    CHECK(send_bytes(sim, ex0, client, "again", 5) == 5);
    CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 5);

    /* An explicit reset ends the connection at once, both ways. */
    vsr_sim_reset(sim, 1, 0);
    CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == -ECONNRESET);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == -ECONNRESET);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, server) == 0);

    /* Isolation is a partition from everyone; a dropped segment stalls
     * the connection the same way a partition does. */
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);
    vsr_sim_isolate(sim, 1, 1);
    before = vsr_sim_now(sim);
    CHECK(send_bytes(sim, ex0, client, "cut", 3) == 3);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == -ECONNRESET);
    CHECK(vsr_sim_now(sim) == before + 50 * MS);
    vsr_sim_isolate(sim, 1, 0);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, server) == 0);
    faults.network.drop_ppm = 1000000;
    vsr_sim_set_faults(sim, &faults);
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);
    before = vsr_sim_now(sim);
    CHECK(send_bytes(sim, ex0, client, "drop", 4) == 4);
    CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == -ECONNRESET);
    CHECK(vsr_sim_now(sim) == before + 50 * MS);

    /* Graceful close: the peer reads what was sent, then end of stream. */
    faults.network.drop_ppm = 0;
    vsr_sim_set_faults(sim, &faults);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, server) == 0);
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);
    CHECK(send_bytes(sim, ex0, client, "bye", 3) == 3);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 3);
    CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 0);
    /* Data reaching the closed end answers with a reset. */
    CHECK(send_bytes(sim, ex1, server, "late", 4) == 4);
    CHECK(settle(sim) == 1);
    CHECK(send_bytes(sim, ex1, server, "late", 4) == -ECONNRESET);
    CHECK(close_fd(sim, ex1, server) == 0);
    CHECK(close_fd(sim, ex1, listener) == 0);
    (void)settle(sim);
    vsr_sim_destroy(sim);
}

/* ------------------------------------------------------------------------
 * CLOSE never completes pending records; rings
 * (decisions/executor-close-and-unregister)
 * --------------------------------------------------------------------- */

static void check_send_cqe(struct vsr_io_executor ex, uint64_t id,
                           int32_t result, uint16_t flags)
{
    struct vsr_io_cqe cqe;

    CHECK(reap(ex, &cqe, 1) == 1);
    CHECK(cqe.user_data == id && cqe.result == result && cqe.flags == flags);
}

static void send_zero_copy(struct vsr_io_executor ex, int fd, const void *bytes,
                           uint32_t length, int32_t result, uint64_t id)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_SEND, fd, id);

    sqe.addr = bytes;
    sqe.length = length;
    sqe.op_flags = VSR_IO_SEND_ZERO_COPY;
    submit(ex, &sqe, 1);
    check_send_cqe(ex, id, result, VSR_IO_CQE_MORE);
}

static void no_cqe(struct vsr_io_executor ex)
{
    struct vsr_io_cqe cqe;

    CHECK(reap(ex, &cqe, 1) == 0);
}

static void advance_to(struct vsr_sim *sim, uint64_t time)
{
    CHECK(vsr_sim_advance(sim) == 0);
    CHECK(vsr_sim_now(sim) == time);
    CHECK(vsr_sim_advance(sim) > 0);
    CHECK(vsr_sim_now(sim) == time);
}

static void fix_file(struct vsr_io_executor ex, uint32_t slot, int32_t fd)
{
    CHECK(ex.ops->update_file(ex.ctx, slot, fd) == 0);
}

static struct vsr_io_sqe option_sqe(uint8_t opcode, int32_t slot,
                                    uint32_t level, uint32_t name, int *value)
{
    struct vsr_io_sqe sqe = make_sqe(opcode, slot, 0x57);

    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.op_flags = (level << 16) | name;
    sqe.addr = value;
    sqe.length = sizeof(*value);
    return sqe;
}

/* The Linux v6.18 selector takes a native int in milliseconds. SO_DOMAIN
 * reports the actual family of the installed file, not a boolean. */
static void test_socket_options(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_SOCKET, -1, 0x50);
    int tcp = open_socket(sim, ex);
    int unix_fd;
    int value = -1;

    CHECK(ex.ops->register_files(ex.ctx, 2) == 0);
    sqe.length = AF_UNIX;
    sqe.op_flags = SOCK_STREAM;
    unix_fd = run(sim, ex, &sqe).result;
    CHECK(unix_fd >= 0);
    fix_file(ex, 0, tcp);
    fix_file(ex, 1, unix_fd);
    sqe = option_sqe(VSR_IO_SQE_GETSOCKOPT, 0, SOL_SOCKET, SO_DOMAIN, &value);
    CHECK(run(sim, ex, &sqe).result == (int32_t)sizeof(value));
    CHECK(value == AF_INET);
    sqe.fd = 1;
    CHECK(run(sim, ex, &sqe).result == (int32_t)sizeof(value));
    CHECK(value == AF_UNIX);
    sqe.length = 1;
    CHECK(run(sim, ex, &sqe).result == -EINVAL);
    sqe = option_sqe(VSR_IO_SQE_GETSOCKOPT, 0, SOL_SOCKET, SO_DOMAIN, NULL);
    CHECK(run(sim, ex, &sqe).result == -EFAULT);

    sqe = option_sqe(VSR_IO_SQE_SETSOCKOPT, 0, IPPROTO_TCP, TCP_RTO_MAX_MS,
                     &value);
    value = 999;
    CHECK(run(sim, ex, &sqe).result == -EINVAL);
    value = 120001;
    CHECK(run(sim, ex, &sqe).result == -EINVAL);
    value = -1;
    CHECK(run(sim, ex, &sqe).result == -EINVAL);
    value = 120000;
    CHECK(run(sim, ex, &sqe).result == 0);
    value = 1000;
    CHECK(run(sim, ex, &sqe).result == 0);
    sqe.length = 1;
    CHECK(run(sim, ex, &sqe).result == -EINVAL);
    sqe.length = sizeof(value);
    sqe.fd = 1;
    CHECK(run(sim, ex, &sqe).result == -EOPNOTSUPP);
    sqe.addr = NULL;
    sqe.fd = 0;
    CHECK(run(sim, ex, &sqe).result == -EFAULT);
    vsr_sim_destroy(sim);
}

/* Independent loss clocks starting at the cut for in-flight bytes, and on
 * the first send for an idle sender. A heal and re-cut before retry neither
 * releases bytes nor changes either deadline. */
static void test_partition_retries(void)
{
    const struct vsr_sim_faults faults = {
        .network = {.partition_retransmit = 1,
                    .delay_min_ns = 20 * MS,
                    .delay_max_ns = 20 * MS,
                    .stall_reset_ns = 70 * MS},
    };
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    int cap = 1250;
    struct vsr_io_sqe sqe;
    uint64_t at;
    char first[] = "ab";
    char second[] = "cd";
    char forward[8];
    char reverse[8];

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    CHECK(tx.ops->register_files(tx.ctx, 1) == 0);
    fix_file(tx, 0, client);
    sqe =
        option_sqe(VSR_IO_SQE_SETSOCKOPT, 0, IPPROTO_TCP, TCP_RTO_MAX_MS, &cap);
    CHECK(run(sim, tx, &sqe).result == 0);
    at = vsr_sim_now(sim);
    sqe = make_sqe(VSR_IO_SQE_SEND, 0, 1);
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.op_flags = VSR_IO_SEND_ZERO_COPY;
    sqe.addr = first;
    sqe.length = 2;
    submit(tx, &sqe, 1);
    check_send_cqe(tx, 1, 2, VSR_IO_CQE_MORE);
    vsr_sim_partition(sim, 0, 1, 1);
    CHECK(timeout_ns(sim, rx, 50 * MS) == -ETIME);
    CHECK(vsr_sim_now(sim) == at + 50 * MS);
    CHECK(send_bytes(sim, rx, server, "xy", 2) == 2);
    sqe.user_data = 2;
    sqe.addr = second;
    submit(tx, &sqe, 1);
    check_send_cqe(tx, 2, 2, VSR_IO_CQE_MORE);
    sqe = make_sqe(VSR_IO_SQE_RECV, 0, 3);
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.addr = reverse;
    sqe.length = sizeof(reverse);
    submit(tx, &sqe, 1);
    sqe.fd = server;
    sqe.flags = 0;
    sqe.addr = forward;
    submit(rx, &sqe, 1);

    advance_to(sim, at + 200 * MS);
    advance_to(sim, at + 250 * MS);
    advance_to(sim, at + 600 * MS);
    advance_to(sim, at + 650 * MS);
    advance_to(sim, at + 1400 * MS);
    advance_to(sim, at + 1450 * MS);
    no_cqe(tx);
    no_cqe(rx);
    CHECK(vsr_sim_inflight(sim, 0) == 3);
    vsr_sim_partition(sim, 0, 1, 0);
    /* Lowering the ceiling doesn't rearm the retry already at 2650 ms. */
    cap = 1000;
    sqe =
        option_sqe(VSR_IO_SQE_SETSOCKOPT, 0, IPPROTO_TCP, TCP_RTO_MAX_MS, &cap);
    CHECK(run(sim, tx, &sqe).result == 0);
    /* Later bytes and FIN are queued behind the still-missing prefix. */
    sqe = make_sqe(VSR_IO_SQE_SEND, 0, 4);
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.addr = "ef";
    sqe.length = 2;
    CHECK(run(sim, tx, &sqe).result == 2);
    sqe = make_sqe(VSR_IO_SQE_SHUTDOWN, 0, 4);
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.length = SHUT_WR;
    CHECK(run(sim, tx, &sqe).result == 0);
    no_cqe(rx);
    CHECK(timeout_ns(sim, rx, 100 * MS) == -ETIME);
    vsr_sim_partition(sim, 0, 1, 1);
    advance_to(sim, at + 2650 * MS);
    no_cqe(tx);
    no_cqe(rx);
    vsr_sim_partition(sim, 0, 1, 0);
    advance_to(sim, at + 3050 * MS);
    check_send_cqe(tx, 3, 2, 0);
    CHECK(memcmp(reverse, "xy", 2) == 0);
    /* The next wait uses the new 1000 ms ceiling. */
    advance_to(sim, at + 3650 * MS);
    check_send_cqe(rx, 3, 6, 0);
    CHECK(memcmp(forward, "abcdef", 6) == 0);
    CHECK(recv_bytes(sim, rx, server, forward, sizeof(forward)) == 0);
    no_cqe(tx);
    advance_to(sim, at + 3690 * MS);
    check_send_cqe(tx, 1, 0, VSR_IO_CQE_NOTIF);
    check_send_cqe(tx, 2, 0, VSR_IO_CQE_NOTIF);
    first[0] = second[0] = 'z';
    CHECK(vsr_sim_advance(sim) == -1);
    no_cqe(tx);
    no_cqe(rx);
    vsr_sim_destroy(sim);
}

/* Check cumulative retry times explicitly through two waits at 120 s. No
 * event on an idle direction, and a fresh cut starts again at 200 ms. */
static void test_default_partition_ceiling(void)
{
    const uint32_t misses_ms[] = {200,   600,   1400,   3000,   6200,  12600,
                                  25400, 51000, 102200, 204600, 324600};
    const struct vsr_sim_faults faults = {
        .network = {.partition_retransmit = 1},
    };
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    uint64_t at;
    char bytes[8];

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    vsr_sim_partition(sim, 0, 1, 1);
    CHECK(vsr_sim_advance(sim) == -1);
    CHECK(send_bytes(sim, tx, client, "a", 1) == 1);
    at = vsr_sim_now(sim);
    for (size_t i = 0; i < sizeof(misses_ms) / sizeof(misses_ms[0]); ++i) {
        advance_to(sim, at + misses_ms[i] * MS);
    }
    vsr_sim_partition(sim, 0, 1, 0);
    advance_to(sim, at + 444600 * MS);
    CHECK(recv_bytes(sim, rx, server, bytes, sizeof(bytes)) == 1);
    CHECK(bytes[0] == 'a' && vsr_sim_advance(sim) == -1);
    vsr_sim_partition(sim, 0, 1, 1);
    CHECK(send_bytes(sim, tx, client, "b", 1) == 1);
    vsr_sim_partition(sim, 0, 1, 0);
    advance_to(sim, at + 444800 * MS);
    CHECK(recv_bytes(sim, rx, server, bytes, sizeof(bytes)) == 1);
    CHECK(bytes[0] == 'b' && vsr_sim_advance(sim) == -1);
    vsr_sim_destroy(sim);
}

/* Reset cancels both loss clocks, whether explicit or caused by a crash.
 * The surviving sender gets its borrow back and a new pair can reuse the
 * old connection entry before either stale retry would have been due. */
static void test_cancelled_partition_retries(void)
{
    const struct vsr_sim_faults faults = {
        .network = {.partition_retransmit = 1,
                    .delay_min_ns = MS,
                    .delay_max_ns = MS},
    };

    for (unsigned crash = 0; crash < 2; ++crash) {
        struct vsr_sim *sim = make_world(seed, 2, &faults);
        struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
        struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
        int listener = listen_on(sim, rx, 1, PORT);
        int client;
        int server;
        uint64_t at;
        char bytes[8];

        connect_pair(sim, tx, rx, listener, 1, &client, &server);
        at = vsr_sim_now(sim);
        send_zero_copy(tx, client, "a", 1, 1, 1);
        vsr_sim_partition(sim, 0, 1, 1);
        CHECK(timeout_ns(sim, rx, 50 * MS) == -ETIME);
        send_zero_copy(rx, server, "b", 1, 1, 2);
        no_cqe(tx);
        no_cqe(rx);
        if (crash) {
            vsr_sim_crash(sim, 1);
            rx = vsr_sim_restart(sim, 1);
            CHECK(rx.ops != NULL && vsr_sim_inflight(sim, 1) == 0);
            listener = listen_on(sim, rx, 1, PORT);
        } else {
            vsr_sim_reset(sim, 0, 1);
        }
        CHECK(vsr_sim_advance(sim) == (crash ? 1 : 2));
        CHECK(vsr_sim_now(sim) == at + 50 * MS);
        check_send_cqe(tx, 1, 0, VSR_IO_CQE_NOTIF);
        if (!crash) {
            check_send_cqe(rx, 2, 0, VSR_IO_CQE_NOTIF);
            CHECK(close_fd(sim, rx, server) == 0);
        }
        CHECK(recv_bytes(sim, tx, client, bytes, sizeof(bytes)) == -ECONNRESET);
        if (!crash) {
            /* Dead retries don't keep even a still-attached connection live. */
            CHECK(vsr_sim_advance(sim) == -1);
        }
        CHECK(close_fd(sim, tx, client) == 0);
        vsr_sim_partition(sim, 0, 1, 0);
        connect_pair(sim, tx, rx, listener, 1, &client, &server);
        vsr_sim_partition(sim, 0, 1, 1);
        CHECK(send_bytes(sim, tx, client, "c", 1) == 1);
        vsr_sim_partition(sim, 0, 1, 0);
        advance_to(sim, at + 251 * MS);
        CHECK(recv_bytes(sim, rx, server, bytes, sizeof(bytes)) == 1);
        CHECK(bytes[0] == 'c');
        CHECK(vsr_sim_advance(sim) == -1);
        no_cqe(tx);
        no_cqe(rx);
        vsr_sim_destroy(sim);
    }
}

/* When a retry would exceed the last representable event time, it stays
 * held. Neither a wrapped retry nor heal can make time move or deliver it. */
static void test_partition_retry_saturation(void)
{
    struct vsr_sim_faults faults = {.network = {.partition_retransmit = 1}};
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    char byte;

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    CHECK(timeout_ns(sim, tx, UINT64_MAX - 300 * MS) == -ETIME);
    faults.network.delay_min_ns = faults.network.delay_max_ns = 500 * MS;
    vsr_sim_set_faults(sim, &faults);
    CHECK(send_bytes(sim, tx, client, "a", 1) == 1);
    CHECK(vsr_sim_advance(sim) == -1); /* Its original delivery saturated. */
    vsr_sim_partition(sim, 0, 1, 1);
    advance_to(sim, UINT64_MAX - 100 * MS);
    vsr_sim_partition(sim, 0, 1, 0);
    CHECK(vsr_sim_advance(sim) == -1);
    CHECK(vsr_sim_now(sim) == UINT64_MAX - 100 * MS);
    vsr_sim_reset(sim, 0, 1);
    CHECK(recv_bytes(sim, rx, server, &byte, 1) == -ECONNRESET);
    vsr_sim_destroy(sim);
}

/* A retry preserves split boundaries and samples the reverse ACK at the
 * retry, not at the original (lost) send. The old ACK timer becomes stale. */
static void test_partition_retry_ack(void)
{
    const struct vsr_sim_faults faults = {
        .network = {.partition_retransmit = 1,
                    .delay_min_ns = MS,
                    .delay_max_ns = MS,
                    .split_ppm = 1000000},
    };
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    uint64_t at;
    char bytes[2];

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    at = vsr_sim_now(sim);
    send_zero_copy(tx, client, "ab", 2, 2, 1);
    vsr_sim_partition(sim, 0, 1, 1);
    CHECK(timeout_ns(sim, tx, 10 * MS) == -ETIME);
    CHECK(send_bytes(sim, rx, server, "x", 1) == 1);
    vsr_sim_partition(sim, 0, 1, 0);
    advance_to(sim, at + 200 * MS);
    CHECK(recv_bytes(sim, rx, server, bytes, 2) == 1 && bytes[0] == 'a');
    CHECK(recv_bytes(sim, rx, server, bytes, 2) == 1 && bytes[0] == 'b');
    no_cqe(tx);
    advance_to(sim, at + 210 * MS);
    check_send_cqe(tx, 1, 0, VSR_IO_CQE_NOTIF);
    CHECK(recv_bytes(sim, tx, client, bytes, 2) == 1 && bytes[0] == 'x');
    CHECK(vsr_sim_advance(sim) == -1);
    vsr_sim_destroy(sim);
}

/* Other network faults still have their own teardown paths in opt-in mode.
 * On a healed route, a random drop in the unheld direction turns a surviving
 * loss into the usual stall, superseding the outstanding retry. */
static void test_partition_and_random_faults(void)
{
    for (unsigned reset = 0; reset < 2; ++reset) {
        struct vsr_sim_faults faults = {
            .network = {.partition_retransmit = 1, .stall_reset_ns = 270 * MS},
        };
        struct vsr_sim *sim = make_world(seed, 2, &faults);
        struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
        struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
        int listener = listen_on(sim, rx, 1, PORT);
        int client;
        int server;
        uint64_t at;
        char bytes[8];

        connect_pair(sim, tx, rx, listener, 1, &client, &server);
        at = vsr_sim_now(sim);
        vsr_sim_partition(sim, 0, 1, 1);
        CHECK(send_bytes(sim, tx, client, "held", 4) == 4);
        vsr_sim_partition(sim, 0, 1, 0);
        faults.network.reset_ppm = reset ? 1000000 : 0;
        faults.network.drop_ppm = reset ? 0 : 1000000;
        vsr_sim_set_faults(sim, &faults);
        CHECK(send_bytes(sim, rx, server, "fault", 5) == 5);
        CHECK(recv_bytes(sim, rx, server, bytes, sizeof(bytes)) == -ECONNRESET);
        CHECK(vsr_sim_now(sim) == at + (reset ? 0 : 270 * MS));
        CHECK(vsr_sim_advance(sim) == -1);
        vsr_sim_destroy(sim);
    }
}

#define ADOPT_BATCH 8

static void adopt_step(struct vsr_sim *sim, struct vsr_io_executor ex,
                       struct vsr_io *io, int32_t *domain_slot,
                       int32_t *cap_slot)
{
    struct vsr_io_op ops[1];
    struct vsr_io_sqe sqes[ADOPT_BATCH];
    struct vsr_io_cqe cqes[ADOPT_BATCH];
    uint32_t count;
    uint32_t flags;
    uint64_t deadline;
    uint64_t now = vsr_sim_now(sim);

    CHECK(vsr_io_poll(io, now, ops, 1, &count, &flags) == VSR_OK);
    CHECK(count == 0 && flags == 0);
    CHECK(vsr_io_prepare(io, now, sqes, ADOPT_BATCH, &count, &deadline) ==
          VSR_OK);
    submit(ex, sqes, count);
    uint32_t done = reap(ex, cqes, ADOPT_BATCH);
    for (uint32_t i = 0; i < count; ++i) {
        const struct vsr_io_sqe *sqe = &sqes[i];
        int value;
        uint32_t c;

        if (sqe->opcode != VSR_IO_SQE_GETSOCKOPT &&
            sqe->opcode != VSR_IO_SQE_SETSOCKOPT) {
            continue;
        }
        CHECK(sqe->flags == VSR_IO_SQE_FIXED_FILE &&
              sqe->length == sizeof(value));
        for (c = 0; c < done && cqes[c].user_data != sqe->user_data; ++c) {
        }
        CHECK(c < done && cqes[c].flags == 0);
        memcpy(&value, sqe->addr, sizeof(value));
        if (sqe->opcode == VSR_IO_SQE_GETSOCKOPT) {
            CHECK(*domain_slot < 0 &&
                  sqe->op_flags == ((SOL_SOCKET << 16) | SO_DOMAIN));
            CHECK(cqes[c].result == (int32_t)sizeof(value) && value == AF_INET);
            *domain_slot = sqe->fd;
        } else {
            CHECK(*cap_slot < 0 && sqe->fd == *domain_slot);
            CHECK(sqe->op_flags == ((IPPROTO_TCP << 16) | TCP_RTO_MAX_MS));
            CHECK(cqes[c].result == 0 && value == 1000);
            *cap_slot = sqe->fd;
        }
    }
    CHECK(vsr_io_complete(io, cqes, done) == VSR_OK);
}

/* Drive the engine's actual adoption batch over the simulator; use a raw
 * byte on the adopted slot to observe the ceiling without a core or wire
 * handshake. NODELAY is off, and no dial address supplies the domain. */
static void test_engine_partition_ceiling(void)
{
    const struct vsr_sim_faults faults = {
        .network = {.partition_retransmit = 1}};
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    const struct vsr_io_options options = {
        .registrar = vsr_sim_registrar(sim, 0),
        .node = 1,
        .handshake = VSR_IO_HANDSHAKE_TRUSTED,
        .limits = {.replicas = 1,
                   .nodes = 1,
                   .authorizations = 1,
                   .links = 1,
                   .link_queue = 1,
                   .streams = 1,
                   .stream_window = 1,
                   .events = 1,
                   .ops = 1,
                   .batch = ADOPT_BATCH,
                   .slabs = 16,
                   .slab_bytes = 4096,
                   .file_slots = 8,
                   .buffer_regions = 4},
        .buffer_group = 1,
        .owner = 42,
        .connect_backoff_ns = MS,
        .handshake_timeout_ns = 1000 * MS,
        .send_coalesce_bytes = 4096,
        .stream_chunk_bytes = 1024,
    };
    struct vsr_io_layout layout;
    struct vsr_io_region metadata;
    struct vsr_io_region payload;
    struct vsr_io *io;
    struct vsr_io_sqe sqe;
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    int32_t domain_slot = -1;
    int32_t cap_slot = -1;
    uint64_t at;
    char byte;

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    CHECK(tx.ops->register_files(tx.ctx, options.limits.file_slots) == 0);
    CHECK(tx.ops->register_buffers(tx.ctx, options.limits.buffer_regions) == 0);
    CHECK(vsr_io_layout(&options, &layout) == VSR_OK);
    CHECK(posix_memalign(&metadata.base, layout.metadata.alignment,
                         layout.metadata.size) == 0);
    metadata.size = layout.metadata.size;
    CHECK(posix_memalign(&payload.base, layout.payload.alignment,
                         layout.payload.size) == 0);
    payload.size = layout.payload.size;
    CHECK(vsr_io_init(&options, &metadata, &payload, &io) == VSR_OK);
    CHECK(vsr_io_node_set(io, 2, NULL) == VSR_OK);
    CHECK(vsr_io_adopt(io, client, 2, 0) == VSR_OK);
    for (unsigned i = 0; i < 8 && cap_slot < 0; ++i) {
        adopt_step(sim, tx, io, &domain_slot, &cap_slot);
    }
    CHECK(domain_slot >= 0 && cap_slot == domain_slot);

    at = vsr_sim_now(sim);
    vsr_sim_partition(sim, 0, 1, 1);
    sqe = make_sqe(VSR_IO_SQE_SEND, cap_slot, 1);
    sqe.flags = VSR_IO_SQE_FIXED_FILE;
    sqe.length = 1;
    sqe.addr = "a";
    CHECK(run(sim, tx, &sqe).result == 1);
    advance_to(sim, at + 200 * MS);
    advance_to(sim, at + 600 * MS);
    advance_to(sim, at + 1400 * MS);
    vsr_sim_partition(sim, 0, 1, 0);
    advance_to(sim, at + 2400 * MS);
    CHECK(recv_bytes(sim, rx, server, &byte, 1) == 1 && byte == 'a');

    CHECK(vsr_io_close(io) == VSR_OK);
    for (unsigned i = 0; i < 8; ++i) {
        struct vsr_io_stats stats;

        adopt_step(sim, tx, io, &domain_slot, &cap_slot);
        vsr_io_get_stats(io, &stats);
        CHECK(stats.failure == 0);
        if (stats.closed) {
            break;
        }
    }
    CHECK(vsr_io_deinit(io) == VSR_OK);
    free(payload.base);
    free(metadata.base);
    vsr_sim_destroy(sim);
}

/* The send result precedes delivery. A read does not ACK, and split pieces
 * of one SEND still release the borrow just once, after 40 ms. */
static void test_delayed_ack(void)
{
    const struct vsr_sim_faults faults = {.network = {.delay_min_ns = MS,
                                                      .delay_max_ns = MS,
                                                      .split_ppm = 1000000}};
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    unsigned char payload[] = "ab";
    unsigned char received[2];
    struct vsr_io_sqe chain[2];
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    uint64_t at;

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    at = vsr_sim_now(sim);
    chain[0] = make_sqe(VSR_IO_SQE_SEND, client, 1);
    chain[0].addr = payload;
    chain[0].length = 2;
    chain[0].flags = VSR_IO_SQE_LINK;
    chain[0].op_flags = VSR_IO_SEND_ZERO_COPY;
    chain[1] = make_sqe(VSR_IO_SQE_NOP, -1, 2);
    submit(tx, chain, 2);
    check_send_cqe(tx, 1, 2, VSR_IO_CQE_MORE);
    check_send_cqe(tx, 2, 0, 0); /* LINK follows the result, not the NOTIF. */
    no_cqe(tx);
    CHECK(vsr_sim_inflight(sim, 0) == 1);
    advance_to(sim, at + MS);
    CHECK(recv_bytes(sim, rx, server, received, 2) == 1);
    CHECK(recv_bytes(sim, rx, server, received + 1, 1) == 1);
    CHECK(memcmp(received, payload, 2) == 0);
    no_cqe(tx);
    CHECK(vsr_sim_inflight(sim, 0) == 1);
    advance_to(sim, at + 41 * MS);
    check_send_cqe(tx, 1, 0, VSR_IO_CQE_NOTIF);
    CHECK(vsr_sim_inflight(sim, 0) == 0);
    CHECK(vsr_sim_advance(sim) == -1);
    no_cqe(tx);
    vsr_sim_destroy(sim);
}

/* A plain reply carries a cumulative ACK, sampled when it is sent, not
 * when it arrives. Neither older flight nor another connection can ACK. */
static void test_piggyback_ack(void)
{
    const struct vsr_sim_faults faults = {
        .network = {.delay_min_ns = MS, .delay_max_ns = MS}};
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
    struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
    int listener = listen_on(sim, rx, 1, PORT);
    int client;
    int server;
    int other_client;
    int other_server;
    uint64_t at;
    char bytes[2];

    connect_pair(sim, tx, rx, listener, 1, &client, &server);
    connect_pair(sim, tx, rx, listener, 1, &other_client, &other_server);
    at = vsr_sim_now(sim);
    send_zero_copy(tx, client, "a", 1, 1, 1);
    send_zero_copy(tx, client, "b", 1, 1, 2);
    CHECK(send_bytes(sim, rx, server, "x", 1) == 1);
    advance_to(sim, at + MS);
    no_cqe(tx);
    CHECK(send_bytes(sim, rx, other_server, "y", 1) == 1);
    /* This send arrives before the reply, but after it was sent. */
    send_zero_copy(tx, client, "c", 1, 1, 3);
    CHECK(send_bytes(sim, rx, server, "z", 1) == 1);
    CHECK(recv_bytes(sim, rx, server, bytes, 2) == 2);
    CHECK(memcmp(bytes, "ab", 2) == 0);
    advance_to(sim, at + 2 * MS);
    check_send_cqe(tx, 1, 0, VSR_IO_CQE_NOTIF);
    check_send_cqe(tx, 2, 0, VSR_IO_CQE_NOTIF);
    no_cqe(tx);
    CHECK(vsr_sim_inflight(sim, 0) == 1);
    advance_to(sim, at + 42 * MS); /* The superseded +41 ms timers are dead. */
    check_send_cqe(tx, 3, 0, VSR_IO_CQE_NOTIF);
    CHECK(vsr_sim_advance(sim) == -1);
    no_cqe(tx);

    /* Reverse traffic on the other connection alone cannot release a send. */
    at = vsr_sim_now(sim);
    send_zero_copy(tx, client, "d", 1, 1, 4);
    advance_to(sim, at + MS);
    CHECK(send_bytes(sim, rx, other_server, "w", 1) == 1);
    advance_to(sim, at + 2 * MS);
    no_cqe(tx);
    advance_to(sim, at + 41 * MS);
    check_send_cqe(tx, 4, 0, VSR_IO_CQE_NOTIF);
    CHECK(vsr_sim_advance(sim) == -1);
    vsr_sim_destroy(sim);
}

/* Two opposing TCP sends posted before either arrives cannot piggyback
 * on one another, even on loopback. A short send only needs to deliver its
 * accepted prefix, but the fixed source stays busy until its NOTIF. */
static void test_loopback_ack(void)
{
    const struct vsr_sim_options options = {
        .seed = seed, .nodes = 1, .delayed_ack_ns = 7 * MS};
    static unsigned char payload[512u * 1024u];
    const struct vsr_io_region region = {payload, sizeof(payload)};
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;
    int listener;
    int tx;
    int rx;
    uint64_t at;

    CHECK(vsr_sim_create(&options, &sim) == 0);
    ex = vsr_sim_executor(sim, 0);
    listener = listen_on(sim, ex, 0, PORT);
    connect_pair(sim, ex, ex, listener, 0, &tx, &rx);
    at = vsr_sim_now(sim);
    /* Neither the empty send nor a send on an unconnected socket waits. */
    send_zero_copy(ex, tx, NULL, 0, 0, 1);
    send_zero_copy(ex, listener, "a", 1, -ENOTCONN, 2);
    CHECK(vsr_sim_advance(sim) == 2 && vsr_sim_now(sim) == at);
    check_send_cqe(ex, 1, 0, VSR_IO_CQE_NOTIF);
    check_send_cqe(ex, 2, 0, VSR_IO_CQE_NOTIF);

    CHECK(ex.ops->register_buffers(ex.ctx, 1) == 0);
    CHECK(ex.ops->update_buffer(ex.ctx, 0, &region) == 0);
    sqe = make_sqe(VSR_IO_SQE_SEND, tx, 3);
    sqe.addr = payload;
    sqe.length = sizeof(payload);
    sqe.flags = VSR_IO_SQE_FIXED_BUFFER;
    sqe.op_flags = VSR_IO_SEND_ZERO_COPY;
    submit(ex, &sqe, 1);
    CHECK(reap(ex, &cqe, 1) == 1);
    CHECK(cqe.user_data == 3 && cqe.flags == VSR_IO_CQE_MORE);
    CHECK(cqe.result > 0 && (size_t)cqe.result < sizeof(payload));
    send_zero_copy(ex, rx, payload, 65536, 65536, 4);
    CHECK(vsr_sim_advance(sim) > 0 && vsr_sim_now(sim) == at);
    no_cqe(ex); /* Both delivered without a RECV, neither has ACKed. */
    CHECK(vsr_sim_inflight(sim, 0) == 2);
    CHECK(ex.ops->update_buffer(ex.ctx, 0, NULL) == -EBUSY);
    advance_to(sim, at + 7 * MS);
    check_send_cqe(ex, 3, 0, VSR_IO_CQE_NOTIF);
    check_send_cqe(ex, 4, 0, VSR_IO_CQE_NOTIF);
    CHECK(ex.ops->update_buffer(ex.ctx, 0, NULL) == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 0);
    CHECK(vsr_sim_advance(sim) == -1);
    no_cqe(ex);

    /* A reply can ACK at the same clock, so long as it was sent after
     * delivery. The two directions share one node, not an ACK mark. */
    CHECK(recv_bytes(sim, ex, rx, payload, 2) == 2);
    at = vsr_sim_now(sim);
    send_zero_copy(ex, tx, "a", 1, 1, 5);
    send_zero_copy(ex, rx, "b", 1, 1, 6);
    CHECK(vsr_sim_advance(sim) > 0 && vsr_sim_now(sim) == at);
    CHECK(send_bytes(sim, ex, tx, "c", 1) == 1);
    CHECK(vsr_sim_advance(sim) > 0 && vsr_sim_now(sim) == at);
    check_send_cqe(ex, 6, 0, VSR_IO_CQE_NOTIF);
    no_cqe(ex);
    advance_to(sim, at + 7 * MS);
    check_send_cqe(ex, 5, 0, VSR_IO_CQE_NOTIF);
    CHECK(vsr_sim_advance(sim) == -1);
    vsr_sim_destroy(sim);
}

/* A held segment never starts an ACK timer. Discard paths release at the
 * point of teardown, even if an ACK timer had already been armed. */
static void test_discarded_sends(void)
{
    enum { PARTITION, DROP, RESET, SEND_RESET, CLOSE, CRASH };

    for (int kind = PARTITION; kind <= CRASH; ++kind) {
        struct vsr_sim_faults faults = {.network = {.delay_min_ns = MS,
                                                    .delay_max_ns = MS,
                                                    .stall_reset_ns = 70 * MS}};
        struct vsr_sim *sim = make_world(seed, 2, &faults);
        struct vsr_io_executor tx = vsr_sim_executor(sim, 0);
        struct vsr_io_executor rx = vsr_sim_executor(sim, 1);
        int listener = listen_on(sim, rx, 1, PORT);
        int client;
        int server;
        uint64_t at;

        connect_pair(sim, tx, rx, listener, 1, &client, &server);
        at = vsr_sim_now(sim);
        faults.network.drop_ppm = kind == DROP ? 1000000 : 0;
        faults.network.reset_ppm = kind == SEND_RESET ? 1000000 : 0;
        vsr_sim_set_faults(sim, &faults);
        send_zero_copy(tx, client, "a", 1, 1, 1);
        no_cqe(tx);
        if (kind == PARTITION || kind == DROP) {
            if (kind == PARTITION) {
                vsr_sim_partition(sim, 0, 1, 1);
                vsr_sim_partition(sim, 0, 1, 0); /* Still stalled. */
            }
            advance_to(sim, at + 70 * MS);
        } else {
            if (kind == RESET || kind == CRASH) {
                if (kind == CRASH) {
                    send_zero_copy(rx, server, "b", 1, 1, 2);
                }
                advance_to(sim, at + MS);
                no_cqe(tx);
                if (kind == RESET) {
                    vsr_sim_reset(sim, 0, 1);
                } else {
                    no_cqe(rx);
                    vsr_sim_crash(sim, 1);
                    CHECK(vsr_sim_inflight(sim, 1) == 0);
                    rx = vsr_sim_restart(sim, 1);
                    CHECK(rx.ops != NULL);
                }
            } else if (kind == CLOSE) {
                CHECK(close_fd(sim, rx, server) == 0);
            }
            at = vsr_sim_now(sim);
            CHECK(vsr_sim_advance(sim) > 0 && vsr_sim_now(sim) == at);
        }
        check_send_cqe(tx, 1, 0, VSR_IO_CQE_NOTIF);
        CHECK(vsr_sim_inflight(sim, 0) == 0);
        if (kind == CLOSE) {
            advance_to(sim, at + MS); /* Only the FIN is left to arrive. */
        }
        CHECK(vsr_sim_advance(sim) == -1);
        no_cqe(tx);
        no_cqe(rx);
        vsr_sim_destroy(sim);
    }
}

static _Alignas(4096) unsigned char ring_memory[4096];

static void test_close_holds(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex0;
    struct vsr_io_executor ex1;
    int listener;
    int client;
    int server;
    int32_t result;
    unsigned char bytes[64];
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;
    struct vsr_io_cqe cqes[2];

    memset(&faults, 0, sizeof(faults));
    faults.network.delay_min_ns = 1 * MS;
    faults.network.delay_max_ns = 1 * MS;
    faults.network.connect_timeout_ns = 100 * MS;
    sim = make_world(seed, 2, &faults);
    ex0 = vsr_sim_executor(sim, 0);
    ex1 = vsr_sim_executor(sim, 1);
    listener = listen_on(sim, ex1, 1, PORT);
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);

    /* A parked RECV survives the CLOSE of its descriptor and still
     * receives; the socket dies (FIN) once the record completes. */
    sqe = make_sqe(VSR_IO_SQE_RECV, server, 0x70);
    sqe.addr = bytes;
    sqe.length = sizeof(bytes);
    submit(ex1, &sqe, 1);
    CHECK(close_fd(sim, ex1, server) == 0);
    CHECK(settle(sim) == 0);
    CHECK(reap(ex1, &cqe, 1) == 0 && vsr_sim_inflight(sim, 1) == 1);
    CHECK(send_bytes(sim, ex0, client, "held", 4) == 4);
    cqe = wait_one(sim, ex1);
    CHECK(cqe.user_data == 0x70 && cqe.result == 4);
    CHECK(memcmp(bytes, "held", 4) == 0);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == 0);
    CHECK(close_fd(sim, ex0, client) == 0);

    /* Cancelling by a closed descriptor is -EBADF; by user_data works and
     * the cancellation, not the close, ends the record. The cancelled
     * record's completion precedes the CANCEL's own. */
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);
    sqe = make_sqe(VSR_IO_SQE_RECV, server, 0x71);
    sqe.addr = bytes;
    sqe.length = sizeof(bytes);
    submit(ex1, &sqe, 1);
    sqe = make_sqe(VSR_IO_SQE_CANCEL, server, 0x72);
    sqe.op_flags = VSR_IO_CANCEL_BY_FD | VSR_IO_CANCEL_ALL;
    submit(ex1, &sqe, 1);
    CHECK(reap(ex1, cqes, 2) == 2);
    CHECK(cqes[0].user_data == 0x71 && cqes[0].result == -ECANCELED);
    CHECK(cqes[1].user_data == 0x72 && cqes[1].result == 1);
    sqe = make_sqe(VSR_IO_SQE_RECV, server, 0x73);
    sqe.addr = bytes;
    sqe.length = sizeof(bytes);
    submit(ex1, &sqe, 1);
    CHECK(close_fd(sim, ex1, server) == 0);
    sqe = make_sqe(VSR_IO_SQE_CANCEL, server, 0x74);
    sqe.op_flags = VSR_IO_CANCEL_BY_FD;
    CHECK(run(sim, ex1, &sqe).result == -EBADF);
    sqe = make_sqe(VSR_IO_SQE_CANCEL, -1, 0x75);
    sqe.offset = 0x73;
    submit(ex1, &sqe, 1);
    CHECK(reap(ex1, cqes, 2) == 2);
    CHECK(cqes[0].user_data == 0x73 && cqes[0].result == -ECANCELED);
    CHECK(cqes[1].user_data == 0x75 && cqes[1].result == 0);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == 0);
    CHECK(close_fd(sim, ex0, client) == 0);

    /* A multishot ACCEPT keeps its listener alive past the CLOSE; a
     * connect still succeeds; cancelling it frees the name. */
    sqe = make_sqe(VSR_IO_SQE_ACCEPT, listener, 0x76);
    sqe.op_flags = VSR_IO_ACCEPT_MULTISHOT;
    submit(ex1, &sqe, 1);
    CHECK(close_fd(sim, ex1, listener) == 0);
    client = connect_to(sim, ex0, 1, PORT, &result);
    CHECK(result == 0);
    cqe = wait_one(sim, ex1);
    CHECK(cqe.user_data == 0x76 && cqe.result >= 0 &&
          (cqe.flags & VSR_IO_CQE_MORE) != 0);
    server = cqe.result;
    sqe = make_sqe(VSR_IO_SQE_CANCEL, -1, 0x77);
    sqe.offset = 0x76;
    submit(ex1, &sqe, 1);
    CHECK(reap(ex1, cqes, 2) == 2);
    CHECK(cqes[0].user_data == 0x76 && cqes[0].result == -ECANCELED &&
          cqes[0].flags == 0);
    CHECK(cqes[1].user_data == 0x77 && cqes[1].result == 0);
    CHECK(close_fd(sim, ex1, server) == 0);
    CHECK(close_fd(sim, ex0, client) == 0);
    client = connect_to(sim, ex0, 1, PORT, &result);
    CHECK(result == -ECONNREFUSED);
    CHECK(close_fd(sim, ex0, client) == 0);
    /* The name is free again. */
    listener = listen_on(sim, ex1, 1, PORT);

    /* Registration before the tables exist is -EINVAL. */
    {
        struct vsr_io_region region = {.base = bytes, .size = sizeof(bytes)};

        CHECK(ex1.ops->update_file(ex1.ctx, 0, listener) == -EINVAL);
        CHECK(ex1.ops->update_buffer(ex1.ctx, 0, &region) == -EINVAL);
        CHECK(ex1.ops->register_files(ex1.ctx, 4) == 0);
        CHECK(ex1.ops->register_buffers(ex1.ctx, 2) == 0);
        CHECK(ex1.ops->update_file(ex1.ctx, 4, listener) == -EINVAL);
        CHECK(ex1.ops->update_buffer(ex1.ctx, 2, &region) == -EINVAL);
        CHECK(ex1.ops->update_file(ex1.ctx, 0, 99) == -EBADF);
        CHECK(ex1.ops->update_buffer(ex1.ctx, 0, &region) == 0);
        CHECK(ex1.ops->update_buffer(ex1.ctx, 0, NULL) == 0);
    }

    /* Provided buffers: an empty ring parks the receive and fails it at
     * the delivery; unregistering under a pending receive is allowed and
     * ends it with -ENOBUFS at its next delivery. */
    {
        struct vsr_io_region memory = {.base = ring_memory,
                                       .size = sizeof(ring_memory)};
        static unsigned char provided[2][8];
        struct vsr_io_buffer buffers[2] = {
            {.base = provided[0], .length = 8, .id = 10},
            {.base = provided[1], .length = 8, .id = 11}};

        CHECK(ex1.ops->buffer_ring(ex1.ctx, 1, 4, 0, &memory) == 0);
        CHECK(ex1.ops->buffer_ring(ex1.ctx, 1, 4, 0, &memory) == -EEXIST);
        CHECK(ex1.ops->buffer_ring(ex1.ctx, 2, 0, 0, NULL) == -ENOENT);
        connect_pair(sim, ex0, ex1, listener, 1, &client, &server);
        sqe = make_sqe(VSR_IO_SQE_RECV, server, 0x78);
        sqe.flags = VSR_IO_SQE_BUFFER_SELECT;
        sqe.buffer_group = 1;
        sqe.op_flags = VSR_IO_RECV_MULTISHOT;
        submit(ex1, &sqe, 1);
        CHECK(settle(sim) == 0);
        CHECK(reap(ex1, &cqe, 1) == 0); /* Parked, not -ENOBUFS. */
        CHECK(send_bytes(sim, ex0, client, "0123456789abcdefghij", 20) == 20);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.user_data == 0x78 && cqe.result == -ENOBUFS &&
              cqe.flags == 0);
        /* The bytes are still queued; two buffers take 16 of them. */
        CHECK(ex1.ops->provide(ex1.ctx, 1, buffers, 2) == 0);
        submit(ex1, &sqe, 1);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.user_data == 0x78 && cqe.result == 8);
        CHECK(cqe.flags == (VSR_IO_CQE_MORE | VSR_IO_CQE_BUFFER));
        CHECK(cqe.buffer_id == 10 && memcmp(provided[0], "01234567", 8) == 0);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == 8 && cqe.buffer_id == 11);
        CHECK(memcmp(provided[1], "89abcdef", 8) == 0);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == -ENOBUFS && cqe.flags == 0);
        /* Pending again with a buffer; unregister; the next delivery
         * terminates the receive and the bytes stay queued. */
        CHECK(ex1.ops->provide(ex1.ctx, 1, buffers, 1) == 0);
        submit(ex1, &sqe, 1);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == 4 && cqe.buffer_id == 10);
        CHECK(memcmp(provided[0], "ghij", 4) == 0);
        CHECK(ex1.ops->provide(ex1.ctx, 1, buffers, 1) == 0);
        CHECK(ex1.ops->buffer_ring(ex1.ctx, 1, 0, 0, NULL) == 0);
        CHECK(settle(sim) == 0);
        CHECK(reap(ex1, &cqe, 1) == 0 && vsr_sim_inflight(sim, 1) == 1);
        CHECK(send_bytes(sim, ex0, client, "more", 4) == 4);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.user_data == 0x78 && cqe.result == -ENOBUFS &&
              cqe.flags == 0);
        CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 4);
        CHECK(memcmp(bytes, "more", 4) == 0);

        /* Incremental consumption: one 16-byte buffer over three
         * deliveries; BUFFER_MORE while it stays at the head. */
        CHECK(ex1.ops->buffer_ring(
                  ex1.ctx, 1, 4, VSR_IO_BUFFER_RING_INCREMENTAL, &memory) == 0);
        buffers[0].length = 16;
        buffers[0].base = bytes;
        CHECK(ex1.ops->provide(ex1.ctx, 1, buffers, 1) == 0);
        submit(ex1, &sqe, 1);
        CHECK(send_bytes(sim, ex0, client, "abcde", 5) == 5);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == 5 && cqe.buffer_id == 10);
        CHECK(cqe.flags ==
              (VSR_IO_CQE_MORE | VSR_IO_CQE_BUFFER | VSR_IO_CQE_BUFFER_MORE));
        CHECK(send_bytes(sim, ex0, client, "fghij", 5) == 5);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == 5 && (cqe.flags & VSR_IO_CQE_BUFFER_MORE) != 0);
        CHECK(memcmp(bytes, "abcdefghij", 10) == 0);
        CHECK(send_bytes(sim, ex0, client, "klmnopqrstuv", 12) == 12);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == 6 &&
              cqe.flags == (VSR_IO_CQE_MORE | VSR_IO_CQE_BUFFER));
        CHECK(memcmp(bytes, "abcdefghijklmnop", 16) == 0);
        cqe = wait_one(sim, ex1);
        CHECK(cqe.result == -ENOBUFS);
        CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 6);
        CHECK(memcmp(bytes, "qrstuv", 6) == 0);
        CHECK(ex1.ops->buffer_ring(ex1.ctx, 1, 0, 0, NULL) == 0);
    }

    /* Zero-copy send: result with MORE, then NOTIF once ACKed. */
    {
        static unsigned char payload[100];

        fill(payload, sizeof(payload), 0x5a);
        sqe = make_sqe(VSR_IO_SQE_SEND, client, 0x79);
        sqe.addr = payload;
        sqe.length = sizeof(payload);
        sqe.op_flags = VSR_IO_SEND_ZERO_COPY;
        submit(ex0, &sqe, 1);
        cqe = wait_one(sim, ex0);
        CHECK(cqe.user_data == 0x79 && cqe.result == 100 &&
              cqe.flags == VSR_IO_CQE_MORE);
        CHECK(vsr_sim_inflight(sim, 0) == 1);
        cqe = wait_one(sim, ex0);
        CHECK(cqe.user_data == 0x79 && cqe.result == 0 &&
              cqe.flags == VSR_IO_CQE_NOTIF);
        CHECK(vsr_sim_inflight(sim, 0) == 0);
        CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 64);
        CHECK(recv_bytes(sim, ex1, server, bytes, sizeof(bytes)) == 36);
    }

    /* LINK: a failing head cancels its chain; a succeeding one runs it. */
    {
        struct vsr_io_sqe chain[3];
        struct vsr_io_cqe results[3];

        chain[0] = make_sqe(VSR_IO_SQE_NOP, -1, 0x7A);
        chain[0].flags = VSR_IO_SQE_LINK;
        chain[1] = make_sqe(VSR_IO_SQE_CLOSE, 999, 0x7B);
        chain[1].flags = VSR_IO_SQE_LINK;
        chain[2] = make_sqe(VSR_IO_SQE_NOP, -1, 0x7C);
        submit(ex0, chain, 3);
        CHECK(reap(ex0, results, 3) == 3);
        CHECK(results[0].user_data == 0x7A && results[0].result == 0);
        CHECK(results[1].user_data == 0x7B && results[1].result == -EBADF);
        CHECK(results[2].user_data == 0x7C && results[2].result == -ECANCELED);
        chain[1] = make_sqe(VSR_IO_SQE_NOP, -1, 0x7B);
        chain[1].flags = VSR_IO_SQE_LINK | VSR_IO_SQE_SKIP_SUCCESS;
        submit(ex0, chain, 3);
        CHECK(reap(ex0, results, 3) == 2);
        CHECK(results[0].user_data == 0x7A && results[1].user_data == 0x7C);
    }
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, server) == 0);
    CHECK(close_fd(sim, ex1, listener) == 0);
    (void)settle(sim);
    vsr_sim_destroy(sim);
}

/* ------------------------------------------------------------------------
 * Crash model
 * --------------------------------------------------------------------- */

struct torn_count {
    uint32_t torn;
    uint32_t crashes;
};

static void count_torn(void *ctx, const struct vsr_sim_trace_event *event)
{
    struct torn_count *count = ctx;

    if (event->kind == VSR_SIM_TRACE_TORN) {
        ++count->torn;
    } else if (event->kind == VSR_SIM_TRACE_CRASH) {
        ++count->crashes;
    }
}

/* Four blocks A B C D: A and B synced, C and D not; then B rewritten
 * unsynced. Returns what survives with the given keep rate. */
static void crash_scenario(uint32_t keep_ppm, bool expect_keep)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_sim_trace trace;
    struct torn_count count;
    static unsigned char blocks[4][BLOCK];
    static unsigned char again[BLOCK];
    unsigned char got[BLOCK];
    uint64_t size = 0;
    size_t read = 0;
    int fd;

    memset(&faults, 0, sizeof(faults));
    faults.disk.unsynced_keep_ppm = keep_ppm;
    faults.disk.latency_min_ns = 1 * MS;
    faults.disk.latency_max_ns = 2 * MS;
    faults.disk.fsync_min_ns = 3 * MS;
    faults.disk.fsync_max_ns = 4 * MS;
    memset(&count, 0, sizeof(count));
    trace.ctx = &count;
    trace.event = count_torn;
    sim = make_world(seed, 1, &faults);
    vsr_sim_set_trace(sim, &trace);
    ex = vsr_sim_executor(sim, 0);
    for (uint32_t b = 0; b < 4; ++b) {
        fill(blocks[b], BLOCK, (unsigned char)(0xA1 + 0x11 * b));
    }
    fill(again, BLOCK, 0xEE);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "log", O_CREAT | O_RDWR);
    CHECK(fd >= 0);
    fsync_dir(sim, ex, "/");
    CHECK(write_at(sim, ex, fd, 0, blocks[0], BLOCK) == (int32_t)BLOCK);
    CHECK(write_at(sim, ex, fd, BLOCK, blocks[1], BLOCK) == (int32_t)BLOCK);
    CHECK(fsync_fd(sim, ex, fd) == 0);
    CHECK(write_at(sim, ex, fd, 2 * BLOCK, blocks[2], BLOCK) == (int32_t)BLOCK);
    CHECK(write_at(sim, ex, fd, 3 * BLOCK, blocks[3], BLOCK) == (int32_t)BLOCK);
    CHECK(write_at(sim, ex, fd, BLOCK, again, BLOCK) == (int32_t)BLOCK);

    /* Before the crash: everything reads as written; the durable view
     * shows the synced prefix only. */
    CHECK(vsr_sim_file_size(sim, 0, "log", &size) == 0 && size == 4 * BLOCK);
    CHECK(vsr_sim_file_read(sim, 0, "log", BLOCK, got, BLOCK, &read) == 0);
    CHECK(read == BLOCK && all_bytes(got, BLOCK, 0xEE));
    CHECK(vsr_sim_file_read(sim, 0, "log", 3 * BLOCK, got, BLOCK, &read) == 0);
    CHECK(read == BLOCK && memcmp(got, blocks[3], BLOCK) == 0);
    CHECK(vsr_sim_file_read_durable(sim, 0, "log", 0, got, BLOCK, &read) == 0);
    CHECK(read == BLOCK && memcmp(got, blocks[0], BLOCK) == 0);
    CHECK(vsr_sim_file_read_durable(sim, 0, "log", BLOCK, got, BLOCK, &read) ==
          0);
    CHECK(read == BLOCK && memcmp(got, blocks[1], BLOCK) == 0);
    CHECK(vsr_sim_file_read_durable(sim, 0, "log", 2 * BLOCK, got, BLOCK,
                                    &read) == 0);
    CHECK(read == BLOCK && all_bytes(got, BLOCK, 0));

    vsr_sim_crash(sim, 0);
    CHECK(count.crashes == 1);
    CHECK(vsr_sim_alive(sim, 0) == 0);
    CHECK(vsr_sim_file_size(sim, 0, "log", &size) == 0 && size == 4 * BLOCK);
    CHECK(vsr_sim_file_read(sim, 0, "log", 0, got, BLOCK, &read) == 0);
    CHECK(read == BLOCK && memcmp(got, blocks[0], BLOCK) == 0);
    CHECK(vsr_sim_file_read(sim, 0, "log", BLOCK, got, BLOCK, &read) == 0);
    if (expect_keep) {
        CHECK(count.torn == 0);
        CHECK(all_bytes(got, BLOCK, 0xEE));
    } else {
        CHECK(count.torn == 3);
        CHECK(memcmp(got, blocks[1], BLOCK) == 0); /* Back to synced. */
    }
    for (uint32_t b = 2; b < 4; ++b) {
        CHECK(vsr_sim_file_read(sim, 0, "log", b * BLOCK, got, BLOCK, &read) ==
              0);
        CHECK(read == BLOCK);
        CHECK(expect_keep ? memcmp(got, blocks[b], BLOCK) == 0
                          : all_bytes(got, BLOCK, 0));
    }
    /* What survived is durable now, and the executor reads it back. */
    ex = vsr_sim_restart(sim, 0);
    CHECK(ex.ops != NULL && vsr_sim_alive(sim, 0) == 1);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "log", O_RDWR);
    CHECK(fd >= 0);
    CHECK(read_at(sim, ex, fd, 2 * BLOCK, got, BLOCK) == (int32_t)BLOCK);
    CHECK(expect_keep ? memcmp(got, blocks[2], BLOCK) == 0
                      : all_bytes(got, BLOCK, 0));
    CHECK(read_at(sim, ex, fd, 4 * BLOCK, got, BLOCK) == 0);
    CHECK(vsr_sim_file_read_durable(sim, 0, "log", 3 * BLOCK, got, BLOCK,
                                    &read) == 0);
    CHECK(expect_keep ? memcmp(got, blocks[3], BLOCK) == 0
                      : all_bytes(got, BLOCK, 0));
    vsr_sim_destroy(sim);
}

static void test_crash_model(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_sim_trace trace;
    struct torn_count count;
    static unsigned char blocks[8][BLOCK];
    unsigned char got[BLOCK];
    struct vsr_io_sqe sqes[2];
    struct vsr_io_cqe cqes[2];
    size_t read = 0;
    uint64_t size = 0;
    uint32_t zero = 0;
    int fd;

    crash_scenario(0, false);
    crash_scenario(1000000, true);

    /* Torn writes at block granularity: one eight-block write, half the
     * blocks kept on average, each one whole or gone. */
    memset(&faults, 0, sizeof(faults));
    faults.disk.unsynced_keep_ppm = 500000;
    memset(&count, 0, sizeof(count));
    trace.ctx = &count;
    trace.event = count_torn;
    sim = make_world(seed, 1, &faults);
    vsr_sim_set_trace(sim, &trace);
    ex = vsr_sim_executor(sim, 0);
    for (uint32_t b = 0; b < 8; ++b) {
        for (size_t i = 0; i < BLOCK; ++i) {
            blocks[b][i] = (unsigned char)((size_t)b * 37 + i);
        }
    }
    fd = open_at(sim, ex, VSR_SIM_ROOT, "torn", O_CREAT | O_RDWR);
    CHECK(fd >= 0);
    fsync_dir(sim, ex, "/");
    CHECK(write_at(sim, ex, fd, 0, blocks[0], 8 * BLOCK) ==
          (int32_t)(8 * BLOCK));
    vsr_sim_crash(sim, 0);
    for (uint32_t b = 0; b < 8; ++b) {
        CHECK(vsr_sim_file_read(sim, 0, "torn", b * BLOCK, got, BLOCK, &read) ==
              0);
        CHECK(read == BLOCK);
        if (all_bytes(got, BLOCK, 0)) {
            ++zero;
        } else {
            CHECK(memcmp(got, blocks[b], BLOCK) == 0);
        }
    }
    CHECK(count.torn == zero);
    printf("sim_world torn: %" PRIu32 " of 8 blocks discarded\n", zero);
    vsr_sim_destroy(sim);

    /* FSYNC covers the blocks written before its submission: a write
     * submitted in the same batch after it is not covered. O_DSYNC
     * writes are durable at completion. */
    faults.disk.unsynced_keep_ppm = 0;
    faults.disk.latency_min_ns = 1 * MS;
    faults.disk.latency_max_ns = 1 * MS;
    faults.disk.fsync_min_ns = 5 * MS;
    faults.disk.fsync_max_ns = 5 * MS;
    sim = make_world(seed, 1, &faults);
    ex = vsr_sim_executor(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "order", O_CREAT | O_RDWR);
    CHECK(write_at(sim, ex, fd, 0, blocks[0], BLOCK) == (int32_t)BLOCK);
    sqes[0] = make_sqe(VSR_IO_SQE_FSYNC, fd, 0x80);
    sqes[1] = make_sqe(VSR_IO_SQE_WRITE, fd, 0x81);
    sqes[1].offset = BLOCK;
    sqes[1].addr = blocks[1];
    sqes[1].length = BLOCK;
    submit(ex, sqes, 2);
    CHECK(settle(sim) > 0);
    CHECK(reap(ex, cqes, 2) == 2);
    CHECK(cqes[0].user_data == 0x81 && cqes[0].result == (int32_t)BLOCK);
    CHECK(cqes[1].user_data == 0x80 && cqes[1].result == 0);
    {
        int sync_fd =
            open_at(sim, ex, VSR_SIM_ROOT, "dsync", O_CREAT | O_RDWR | O_DSYNC);

        CHECK(sync_fd >= 0);
        CHECK(write_at(sim, ex, sync_fd, 0, blocks[2], BLOCK) ==
              (int32_t)BLOCK);
    }
    fsync_dir(sim, ex, "/");
    vsr_sim_crash(sim, 0);
    CHECK(vsr_sim_file_read(sim, 0, "order", 0, got, BLOCK, &read) == 0);
    CHECK(memcmp(got, blocks[0], BLOCK) == 0);
    CHECK(vsr_sim_file_read(sim, 0, "order", BLOCK, got, BLOCK, &read) == 0);
    CHECK(all_bytes(got, BLOCK, 0));
    CHECK(vsr_sim_file_read(sim, 0, "dsync", 0, got, BLOCK, &read) == 0);
    CHECK(memcmp(got, blocks[2], BLOCK) == 0);
    vsr_sim_destroy(sim);

    /* A file unlinked while open goes at a crash that keeps the removal; a
     * WRITE whose latency has not elapsed is lost entirely. */
    faults.disk.unsynced_keep_ppm = 1000000;
    faults.disk.latency_min_ns = 10 * MS;
    faults.disk.latency_max_ns = 10 * MS;
    sim = make_world(seed, 1, &faults);
    ex = vsr_sim_executor(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "gone", O_CREAT | O_RDWR);
    CHECK(unlink_at(sim, ex, "gone", 0) == 0);
    CHECK(write_at(sim, ex, fd, 0, blocks[0], BLOCK) == (int32_t)BLOCK);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "late", O_CREAT | O_RDWR);
    sqes[0] = make_sqe(VSR_IO_SQE_WRITE, fd, 0x82);
    sqes[0].addr = blocks[0];
    sqes[0].length = BLOCK;
    submit(ex, sqes, 1);
    CHECK(vsr_sim_inflight(sim, 0) == 1);
    vsr_sim_crash(sim, 0);
    CHECK(vsr_sim_inflight(sim, 0) == 0);
    CHECK(vsr_sim_file_size(sim, 0, "gone", &size) == -ENOENT);
    CHECK(vsr_sim_dir_count(sim, 0, ".", &zero) == 0 && zero == 1);
    CHECK(vsr_sim_file_size(sim, 0, "late", &size) == 0 && size == 0);
    vsr_sim_destroy(sim);
}

/* ------------------------------------------------------------------------
 * Crash model: names (decisions/sim-crash-loses-names)
 * --------------------------------------------------------------------- */

#define KEEP_ALL 1000000u
#define KEEP_HALF 500000u

static struct vsr_sim *names_world(uint64_t world_seed, uint32_t keep_ppm)
{
    struct vsr_sim_faults faults;

    memset(&faults, 0, sizeof(faults));
    faults.disk.unsynced_keep_ppm = keep_ppm;
    return make_world(world_seed, 1, &faults);
}

/* Creates path with `blocks` durable blocks of `value`. Its name stays at
 * risk. */
static void put(struct vsr_sim *sim, struct vsr_io_executor ex,
                const char *path, uint32_t blocks, unsigned char value)
{
    unsigned char bytes[BLOCK];
    int fd = open_at(sim, ex, VSR_SIM_ROOT, path,
                     O_CREAT | O_EXCL | O_RDWR | O_DSYNC);

    CHECK(fd >= 0);
    fill(bytes, BLOCK, value);
    for (uint32_t b = 0; b < blocks; ++b) {
        CHECK(write_at(sim, ex, fd, b * BLOCK, bytes, BLOCK) == (int32_t)BLOCK);
    }
    CHECK(close_fd(sim, ex, fd) == 0);
}

/* Whether path is a file of exactly `blocks` blocks of `value`. */
static bool holds(const struct vsr_sim *sim, const char *path, uint32_t blocks,
                  unsigned char value)
{
    unsigned char got[BLOCK];
    uint64_t size = 0;
    size_t read = 0;

    if (vsr_sim_file_size(sim, 0, path, &size) != 0 || size != blocks * BLOCK) {
        return false;
    }
    for (uint32_t b = 0; b < blocks; ++b) {
        CHECK(vsr_sim_file_read(sim, 0, path, b * BLOCK, got, BLOCK, &read) ==
              0);
        if (read != BLOCK || !all_bytes(got, BLOCK, value)) {
            return false;
        }
    }
    return true;
}

static bool is_dir(const struct vsr_sim *sim, const char *path)
{
    uint32_t count;

    return vsr_sim_dir_count(sim, 0, path, &count) == 0;
}

static bool missing(const struct vsr_sim *sim, const char *path)
{
    uint32_t count;

    return vsr_sim_dir_count(sim, 0, path, &count) == -ENOENT;
}

static uint32_t names_in(const struct vsr_sim *sim, const char *path)
{
    uint32_t count = 0;

    CHECK(vsr_sim_dir_count(sim, 0, path, &count) == 0);
    return count;
}

/* What code that replaces, moves or removes files sees of a missing
 * directory fsync: nothing unsynced survives. */
static void test_crash_names(void)
{
    struct vsr_sim *sim = names_world(seed, 0);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    unsigned char bytes[BLOCK];
    unsigned char got[BLOCK];
    size_t read = 0;
    int fd;

    /* A created file goes, though its bytes were fsynced and it is open. */
    fd = open_at(sim, ex, VSR_SIM_ROOT, "a", O_CREAT | O_RDWR);
    fill(bytes, BLOCK, 0x11);
    CHECK(write_at(sim, ex, fd, 0, bytes, BLOCK) == (int32_t)BLOCK);
    CHECK(fsync_fd(sim, ex, fd) == 0);
    CHECK(mkdir_at(sim, ex, "d") == 0);
    vsr_sim_crash(sim, 0);
    CHECK(names_in(sim, "/") == 0);
    ex = vsr_sim_restart(sim, 0);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "a", O_RDWR) == -ENOENT);

    /* A rename goes back to the old name. */
    put(sim, ex, "a", 1, 0x21);
    fsync_dir(sim, ex, "/");
    CHECK(rename_at(sim, ex, "a", "b") == 0);
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "a", 1, 0x21) && missing(sim, "b"));
    ex = vsr_sim_restart(sim, 0);

    /* A rename over a file brings both back, each with its own bytes. */
    put(sim, ex, "b", 2, 0x22);
    fsync_dir(sim, ex, "/");
    CHECK(rename_at(sim, ex, "a", "b") == 0);
    CHECK(holds(sim, "b", 1, 0x21) && names_in(sim, "/") == 1);
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "a", 1, 0x21) && holds(sim, "b", 2, 0x22));
    CHECK(names_in(sim, "/") == 2);
    ex = vsr_sim_restart(sim, 0);

    /* Once the directory is fsynced, the replaced file never comes back. */
    CHECK(rename_at(sim, ex, "a", "b") == 0);
    fsync_dir(sim, ex, "/");
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "b", 1, 0x21) && names_in(sim, "/") == 1);
    ex = vsr_sim_restart(sim, 0);

    /* A new file under a removed one's name, then the fsync. */
    CHECK(unlink_at(sim, ex, "b", 0) == 0);
    put(sim, ex, "b", 1, 0x23);
    fsync_dir(sim, ex, "/");
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "b", 1, 0x23) && names_in(sim, "/") == 1);
    ex = vsr_sim_restart(sim, 0);

    /* A removed file comes back with what its blocks keep: the synced block
     * and, for what was written after, zeros. */
    fd = open_at(sim, ex, VSR_SIM_ROOT, "b", O_RDWR);
    CHECK(write_at(sim, ex, fd, BLOCK, bytes, BLOCK) == (int32_t)BLOCK);
    CHECK(unlink_at(sim, ex, "b", 0) == 0);
    CHECK(write_at(sim, ex, fd, 0, bytes, BLOCK) == (int32_t)BLOCK);
    CHECK(close_fd(sim, ex, fd) == 0);
    CHECK(missing(sim, "b"));
    vsr_sim_crash(sim, 0);
    CHECK(vsr_sim_file_read(sim, 0, "b", 0, got, BLOCK, &read) == 0);
    CHECK(read == BLOCK && all_bytes(got, BLOCK, 0x23));
    CHECK(vsr_sim_file_read(sim, 0, "b", BLOCK, got, BLOCK, &read) == 0);
    CHECK(read == BLOCK && all_bytes(got, BLOCK, 0));
    ex = vsr_sim_restart(sim, 0);

    /* A removed directory comes back under the same rules, open or not. */
    CHECK(mkdir_at(sim, ex, "d") == 0);
    CHECK(mkdir_at(sim, ex, "e") == 0);
    put(sim, ex, "d/f", 1, 0x24);
    fsync_dir(sim, ex, "/");
    fsync_dir(sim, ex, "d");
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "d", O_RDONLY | O_DIRECTORY) >= 0);
    CHECK(unlink_at(sim, ex, "d/f", 0) == 0);
    CHECK(unlink_at(sim, ex, "d", AT_REMOVEDIR) == 0);
    CHECK(unlink_at(sim, ex, "e", AT_REMOVEDIR) == 0);
    CHECK(names_in(sim, "/") == 1);
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "d/f", 1, 0x24) && is_dir(sim, "e"));
    CHECK(names_in(sim, "/") == 3);
    vsr_sim_destroy(sim);

    /* Everything survives at 1000000, and nothing is drawn. */
    {
        struct vsr_sim *twin = names_world(seed, KEEP_ALL);

        sim = names_world(seed, KEEP_ALL);
        ex = vsr_sim_executor(sim, 0);
        put(sim, ex, "a", 1, 0x31);
        CHECK(mkdir_at(sim, ex, "d") == 0);
        CHECK(rename_at(sim, ex, "a", "d/a") == 0);
        put(sim, ex, "b", 1, 0x32);
        CHECK(unlink_at(sim, ex, "b", 0) == 0);
        vsr_sim_crash(sim, 0);
        CHECK(holds(sim, "d/a", 1, 0x31) && names_in(sim, "/") == 1);
        CHECK(vsr_sim_random(sim) == vsr_sim_random(twin));
        vsr_sim_destroy(twin);
        vsr_sim_destroy(sim);
    }
}

/* Which FSYNC covers which change. */
static void test_crash_names_fsync(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_io_sqe sqes[2];
    struct vsr_io_cqe cqes[2];
    int root;
    int dir;

    /* One out when a change completes doesn't cover it, though it ends
     * later; it covers the change that had completed. */
    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = 1 * MS;
    faults.disk.latency_max_ns = 1 * MS;
    faults.disk.fsync_min_ns = 5 * MS;
    faults.disk.fsync_max_ns = 5 * MS;
    sim = make_world(seed, 1, &faults);
    ex = vsr_sim_executor(sim, 0);
    root = open_at(sim, ex, VSR_SIM_ROOT, "/", O_RDONLY | O_DIRECTORY);
    CHECK(mkdir_at(sim, ex, "before") == 0);
    sqes[0] = make_sqe(VSR_IO_SQE_FSYNC, root, 0x90);
    sqes[1] = make_sqe(VSR_IO_SQE_MKDIRAT, VSR_SIM_ROOT, 0x91);
    sqes[1].addr = "after";
    submit(ex, sqes, 2);
    (void)settle(sim);
    CHECK(reap(ex, cqes, 2) == 2);
    CHECK(cqes[0].user_data == 0x91 && cqes[0].result == 0);
    CHECK(cqes[1].user_data == 0x90 && cqes[1].result == 0);
    CHECK(is_dir(sim, "after"));
    vsr_sim_crash(sim, 0);
    CHECK(is_dir(sim, "before") && missing(sim, "after"));
    ex = vsr_sim_restart(sim, 0);

    /* One still out at the crash covers nothing. */
    root = open_at(sim, ex, VSR_SIM_ROOT, "/", O_RDONLY | O_DIRECTORY);
    CHECK(mkdir_at(sim, ex, "after") == 0);
    sqes[0] = make_sqe(VSR_IO_SQE_FSYNC, root, 0x92);
    submit(ex, sqes, 1);
    vsr_sim_crash(sim, 0);
    CHECK(is_dir(sim, "before") && missing(sim, "after"));
    vsr_sim_destroy(sim);

    /* One that fails covers nothing, nor does one of another directory. */
    sim = names_world(seed, 0);
    ex = vsr_sim_executor(sim, 0);
    CHECK(mkdir_at(sim, ex, "d") == 0);
    fsync_dir(sim, ex, "/");
    root = open_at(sim, ex, VSR_SIM_ROOT, "/", O_RDONLY | O_DIRECTORY);
    dir = open_at(sim, ex, VSR_SIM_ROOT, "d", O_RDONLY | O_DIRECTORY);
    put(sim, ex, "a", 1, 0x41);
    memset(&faults, 0, sizeof(faults));
    faults.disk.error_ppm = 1000000;
    vsr_sim_set_faults(sim, &faults);
    CHECK(fsync_fd(sim, ex, root) == -EIO);
    faults.disk.error_ppm = 0;
    vsr_sim_set_faults(sim, &faults);
    CHECK(fsync_fd(sim, ex, dir) == 0);
    vsr_sim_crash(sim, 0);
    CHECK(is_dir(sim, "d") && names_in(sim, "/") == 1);
    ex = vsr_sim_restart(sim, 0);

    /* One of either directory covers a rename between two. */
    put(sim, ex, "a", 1, 0x42);
    put(sim, ex, "b", 1, 0x43);
    fsync_dir(sim, ex, "/");
    CHECK(rename_at(sim, ex, "a", "d/a") == 0);
    fsync_dir(sim, ex, "d");
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "d/a", 1, 0x42) && missing(sim, "a"));
    ex = vsr_sim_restart(sim, 0);
    CHECK(rename_at(sim, ex, "b", "d/b") == 0);
    fsync_dir(sim, ex, "/");
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "d/b", 1, 0x43) && missing(sim, "b"));
    ex = vsr_sim_restart(sim, 0);

    /* A durable change makes the ones it builds on durable: the creation of
     * its directory, and the earlier changes of its name. Nothing else. */
    CHECK(mkdir_at(sim, ex, "n") == 0);
    put(sim, ex, "other", 1, 0x44);
    put(sim, ex, "c", 1, 0x45);
    CHECK(rename_at(sim, ex, "c", "n/c") == 0);
    put(sim, ex, "c", 1, 0x46);
    fsync_dir(sim, ex, "n");
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "n/c", 1, 0x45));
    CHECK(missing(sim, "c") && missing(sim, "other"));
    ex = vsr_sim_restart(sim, 0);

    /* So does the durable removal of a directory: what was removed inside
     * it doesn't come back, under a new directory of that name either. */
    CHECK(unlink_at(sim, ex, "n/c", 0) == 0);
    CHECK(unlink_at(sim, ex, "n", AT_REMOVEDIR) == 0);
    fsync_dir(sim, ex, "/");
    CHECK(mkdir_at(sim, ex, "n") == 0);
    fsync_dir(sim, ex, "/");
    vsr_sim_crash(sim, 0);
    CHECK(names_in(sim, "n") == 0);
    vsr_sim_destroy(sim);
}

/* The used bytes follow the files, seen through the capacity. */
static void test_crash_names_space(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    unsigned char bytes[4 * BLOCK];
    int removed;
    int fd;

    memset(&faults, 0, sizeof(faults));
    faults.disk.capacity_bytes = 4 * BLOCK;
    sim = make_world(seed, 1, &faults);
    ex = vsr_sim_executor(sim, 0);
    fill(bytes, sizeof(bytes), 0x51);
    CHECK(mkdir_at(sim, ex, "d") == 0);
    put(sim, ex, "a", 2, 0x52);
    fsync_dir(sim, ex, "/");

    /* A removed file counts until its last descriptor closes. */
    fd = open_at(sim, ex, VSR_SIM_ROOT, "d/b", O_CREAT | O_RDWR | O_DSYNC);
    fsync_dir(sim, ex, "d");
    removed = open_at(sim, ex, VSR_SIM_ROOT, "a", O_RDWR);
    CHECK(unlink_at(sim, ex, "a", 0) == 0);
    CHECK(write_at(sim, ex, fd, 0, bytes, 3 * BLOCK) == -ENOSPC);
    CHECK(close_fd(sim, ex, removed) == 0);
    CHECK(write_at(sim, ex, fd, 0, bytes, 3 * BLOCK) == 3 * (int32_t)BLOCK);

    /* The crash brings it back, past the capacity: five blocks of four. */
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "a", 2, 0x52) && holds(sim, "d/b", 3, 0x51));
    ex = vsr_sim_restart(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "d/b", O_RDWR | O_DSYNC);
    CHECK(write_at(sim, ex, fd, 3 * BLOCK, bytes, BLOCK) == -ENOSPC);

    /* Removed again, it leaves room for one block, and its removal becoming
     * durable takes nothing more off. */
    CHECK(unlink_at(sim, ex, "a", 0) == 0);
    CHECK(write_at(sim, ex, fd, 3 * BLOCK, bytes, 2 * BLOCK) == -ENOSPC);
    fsync_dir(sim, ex, "/");
    CHECK(write_at(sim, ex, fd, 3 * BLOCK, bytes, 2 * BLOCK) == -ENOSPC);
    CHECK(write_at(sim, ex, fd, 3 * BLOCK, bytes, BLOCK) == (int32_t)BLOCK);
    CHECK(close_fd(sim, ex, fd) == 0);

    /* A removal while open, lost or kept, counts the file once. */
    removed = open_at(sim, ex, VSR_SIM_ROOT, "d/b", O_RDWR);
    CHECK(unlink_at(sim, ex, "d/b", 0) == 0);
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "d/b", 4, 0x51));
    ex = vsr_sim_restart(sim, 0);
    removed = open_at(sim, ex, VSR_SIM_ROOT, "d/b", O_RDWR);
    CHECK(unlink_at(sim, ex, "d/b", 0) == 0);
    fsync_dir(sim, ex, "d");
    fd = open_at(sim, ex, VSR_SIM_ROOT, "c", O_CREAT | O_RDWR);
    CHECK(write_at(sim, ex, fd, 0, bytes, BLOCK) == -ENOSPC);
    vsr_sim_crash(sim, 0);
    ex = vsr_sim_restart(sim, 0);

    /* The blocks of a lost create are free. */
    put(sim, ex, "c", 4, 0x53);
    vsr_sim_crash(sim, 0);
    CHECK(missing(sim, "c"));
    ex = vsr_sim_restart(sim, 0);
    put(sim, ex, "c", 4, 0x54);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "c", O_RDWR);
    CHECK(write_at(sim, ex, fd, 4 * BLOCK, bytes, BLOCK) == -ENOSPC);
    vsr_sim_destroy(sim);
}

/* One change of a rule case, with the changes it builds on written out by
 * hand: bit i is change i of the case. */
struct name_change {
    enum {
        CHANGE_END,
        CHANGE_PUT,
        CHANGE_MKDIR,
        CHANGE_MOVE,
        CHANGE_REMOVE,
        CHANGE_RMDIR
    } kind;
    const char *path;
    const char *to;
    uint32_t value; /* PUT: one block of it. */
    uint32_t builds_on;
};

/* A name that exists after the crash exactly when every change of `with` is
 * kept and none of `without` is; a file of one block of `value`, or with 0 a
 * directory. */
struct name_result {
    const char *path;
    uint32_t value;
    uint32_t with;
    uint32_t without;
};

struct name_case {
    const char *rule;
    struct name_change before[6]; /* Made durable. */
    struct name_change changes[5];
    struct name_result results[7];
};

#define C0 1u
#define C1 2u
#define C2 4u
#define C3 8u

static const struct name_case name_cases[] = {
    {.rule = "a name's removal, then its creation",
     .before = {{CHANGE_PUT, "a", NULL, 1, 0}},
     .changes = {{CHANGE_REMOVE, "a", NULL, 0, 0},
                 {CHANGE_PUT, "a", NULL, 2, C0},
                 {CHANGE_PUT, "b", NULL, 3, 0}},
     .results = {{"a", 1, 0, C0}, {"a", 2, C0 | C1, 0}, {"b", 3, C2, 0}}},
    {.rule = "both names of a rename, and the file it replaced",
     .before = {{CHANGE_PUT, "a", NULL, 1, 0}, {CHANGE_PUT, "b", NULL, 2, 0}},
     .changes = {{CHANGE_MOVE, "a", "b", 0, 0},
                 {CHANGE_PUT, "a", NULL, 3, C0},
                 {CHANGE_REMOVE, "b", NULL, 0, C0},
                 {CHANGE_MKDIR, "c", NULL, 0, 0}},
     .results = {{"a", 1, 0, C0},
                 {"b", 2, 0, C0},
                 {"a", 3, C0 | C1, 0},
                 {"b", 1, C0, C2},
                 {"c", 0, C3, 0}}},
    {.rule = "a file moved twice",
     .before = {{CHANGE_PUT, "a", NULL, 1, 0}},
     .changes = {{CHANGE_MOVE, "a", "b", 0, 0}, {CHANGE_MOVE, "b", "c", 0, C0}},
     .results = {{"a", 1, 0, C0}, {"b", 1, C0, C1}, {"c", 1, C0 | C1, 0}}},
    {.rule = "the creation of the directory, not that of its neighbour",
     .changes = {{CHANGE_MKDIR, "d", NULL, 0, 0},
                 {CHANGE_PUT, "f", NULL, 1, 0},
                 {CHANGE_MOVE, "f", "d/f", 0, C0 | C1},
                 {CHANGE_MKDIR, "e", NULL, 0, 0}},
     .results = {{"d", 0, C0, 0},
                 {"f", 1, C1, C2},
                 {"d/f", 1, C0 | C1 | C2, 0},
                 {"e", 0, C3, 0}}},
    {.rule = "the removal of a directory, on what left it",
     .before = {{CHANGE_MKDIR, "d", NULL, 0, 0},
                {CHANGE_PUT, "d/f", NULL, 1, 0},
                {CHANGE_PUT, "d/g", NULL, 2, 0}},
     .changes = {{CHANGE_REMOVE, "d/f", NULL, 0, 0},
                 {CHANGE_MOVE, "d/g", "g", 0, 0},
                 {CHANGE_RMDIR, "d", NULL, 0, C0 | C1}},
     .results = {{"d", 0, 0, C2},
                 {"d/f", 1, 0, C0},
                 {"d/g", 2, 0, C1},
                 {"g", 2, C1, 0}}},
    {.rule = "the replacement of a directory, on what left it",
     .before = {{CHANGE_MKDIR, "d", NULL, 0, 0},
                {CHANGE_PUT, "d/f", NULL, 1, 0},
                {CHANGE_MKDIR, "e", NULL, 0, 0},
                {CHANGE_PUT, "e/h", NULL, 2, 0}},
     .changes = {{CHANGE_REMOVE, "d/f", NULL, 0, 0},
                 {CHANGE_MOVE, "e", "d", 0, C0}},
     .results = {{"d", 0, 0, 0},
                 {"d/f", 1, 0, C0},
                 {"e/h", 2, 0, C1},
                 {"d/h", 2, C1, 0}}},
    /* Without it d/q/r would hold d, and no path would reach either. */
    {.rule = "a directory moved below one that moved out of it",
     .before = {{CHANGE_MKDIR, "d", NULL, 0, 0},
                {CHANGE_MKDIR, "d/q", NULL, 0, 0},
                {CHANGE_MKDIR, "d/q/r", NULL, 0, 0}},
     .changes = {{CHANGE_MOVE, "d/q", "q", 0, 0},
                 {CHANGE_MOVE, "d", "q/r/d", 0, C0}},
     .results = {{"d", 0, 0, C1},
                 {"d/q/r", 0, 0, C0},
                 {"q/r", 0, C0, 0},
                 {"q/r/d", 0, C1, 0}}},
    {.rule = "moves that don't meet are independent",
     .before = {{CHANGE_MKDIR, "d", NULL, 0, 0},
                {CHANGE_MKDIR, "d/q", NULL, 0, 0},
                {CHANGE_MKDIR, "d/q/r", NULL, 0, 0},
                {CHANGE_MKDIR, "e", NULL, 0, 0},
                {CHANGE_PUT, "f", NULL, 1, 0}},
     .changes = {{CHANGE_MOVE, "d/q", "q", 0, 0},
                 {CHANGE_MOVE, "d", "e/d", 0, 0},
                 {CHANGE_MOVE, "f", "g", 0, 0},
                 {CHANGE_MOVE, "q/r", "q/s", 0, 0}},
     .results = {{"q/r", 0, C0, C3},
                 {"q/s", 0, C0 | C3, 0},
                 {"d", 0, 0, C1},
                 {"e/d", 0, C1, 0},
                 {"f", 1, 0, C2},
                 {"g", 1, C2, 0}}},
    {.rule = "a moved directory takes the changes inside along",
     .before = {{CHANGE_MKDIR, "d", NULL, 0, 0}},
     .changes = {{CHANGE_MOVE, "d", "e", 0, 0},
                 {CHANGE_PUT, "e/f", NULL, 1, 0}},
     .results = {{"d", 0, 0, C0},
                 {"e", 0, C0, 0},
                 {"d/f", 1, C1, C0},
                 {"e/f", 1, C0 | C1, 0}}},
};

static void make_change(struct vsr_sim *sim, struct vsr_io_executor ex,
                        const struct name_change *change)
{
    switch (change->kind) {
    case CHANGE_PUT:
        put(sim, ex, change->path, 1, (unsigned char)change->value);
        break;
    case CHANGE_MKDIR:
        CHECK(mkdir_at(sim, ex, change->path) == 0);
        break;
    case CHANGE_MOVE:
        CHECK(rename_at(sim, ex, change->path, change->to) == 0);
        break;
    case CHANGE_REMOVE:
        CHECK(unlink_at(sim, ex, change->path, 0) == 0);
        break;
    case CHANGE_RMDIR:
        CHECK(unlink_at(sim, ex, change->path, AT_REMOVEDIR) == 0);
        break;
    case CHANGE_END:
    default:
        CHECK(false);
        break;
    }
}

static void check_results(const struct vsr_sim *sim,
                          const struct name_case *names, uint32_t kept)
{
    for (const struct name_result *result = names->results;
         result->path != NULL; ++result) {
        bool expected = (kept & result->with) == result->with &&
                        (kept & result->without) == 0;
        bool found = result->value == 0 ? is_dir(sim, result->path)
                                        : holds(sim, result->path, 1,
                                                (unsigned char)result->value);

        if (found != expected) {
            fprintf(stderr, "%s: kept 0x%" PRIx32 ", %s (%" PRIu32 ")\n",
                    names->rule, kept, result->path, result->value);
        }
        CHECK(found == expected);
    }
}

/* Each rule of what builds on what, at keep rates between. A twin world that
 * doesn't crash gives the draws: one for each change that builds on no lost
 * one, oldest first, and no more. */
static void test_crash_names_rules(void)
{
    for (size_t c = 0; c < sizeof(name_cases) / sizeof(name_cases[0]); ++c) {
        const struct name_case *names = &name_cases[c];
        uint32_t outcomes = 0; /* Bit per set of kept changes seen. */

        for (uint64_t s = 0; s < 64; ++s) {
            struct vsr_sim *sim = names_world(seed + s, KEEP_HALF);
            struct vsr_sim *twin = names_world(seed + s, KEEP_HALF);
            struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
            struct vsr_sim_faults faults;
            uint32_t kept = 0;

            for (const struct name_change *change = names->before;
                 change->kind != CHANGE_END; ++change) {
                make_change(sim, ex, change);
            }
            fsync_dir(sim, ex, "/");
            for (const struct name_change *change = names->before;
                 change->kind != CHANGE_END; ++change) {
                if (change->kind == CHANGE_MKDIR) {
                    fsync_dir(sim, ex, change->path);
                }
            }
            for (uint32_t i = 0; names->changes[i].kind != CHANGE_END; ++i) {
                uint32_t needs = names->changes[i].builds_on;

                make_change(sim, ex, &names->changes[i]);
                if ((kept & needs) == needs &&
                    vsr_sim_random_below(twin, 1000000) < KEEP_HALF) {
                    kept |= 1u << i;
                }
            }
            vsr_sim_crash(sim, 0);
            check_results(sim, names, kept);
            CHECK(vsr_sim_random(sim) == vsr_sim_random(twin));
            outcomes |= 1u << kept;

            /* What survived is durable: a crash that keeps nothing unsynced
             * changes nothing more. */
            memset(&faults, 0, sizeof(faults));
            vsr_sim_set_faults(sim, &faults);
            CHECK(vsr_sim_restart(sim, 0).ops != NULL);
            vsr_sim_crash(sim, 0);
            check_results(sim, names, kept);
            vsr_sim_destroy(twin);
            vsr_sim_destroy(sim);
        }
        /* The seeds reach nothing kept, the oldest alone, and everything. */
        CHECK((outcomes & 1u) != 0 && (outcomes & (1u << C0)) != 0);
        for (uint32_t i = 0, all = 0; i < 5; ++i) {
            if (names->changes[i].kind == CHANGE_END) {
                CHECK((outcomes & (1u << all)) != 0);
                break;
            }
            all |= 1u << i;
        }
    }
}

/* One seed keeps the same names twice; another keeps others. */
static void test_crash_names_replay(void)
{
    uint32_t kept[3] = {0, 0, 0};

    for (uint32_t run_index = 0; run_index < 3; ++run_index) {
        struct vsr_sim *sim =
            names_world(run_index < 2 ? seed : seed + 1, KEEP_HALF);
        struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
        char name[2] = {'\0', '\0'};

        for (uint32_t i = 0; i < 24; ++i) {
            name[0] = (char)('a' + i);
            put(sim, ex, name, 1, (unsigned char)(i + 1));
        }
        vsr_sim_crash(sim, 0);
        for (uint32_t i = 0; i < 24; ++i) {
            name[0] = (char)('a' + i);
            if (holds(sim, name, 1, (unsigned char)(i + 1))) {
                kept[run_index] |= 1u << i;
            } else {
                CHECK(missing(sim, name));
            }
        }
        vsr_sim_destroy(sim);
    }
    CHECK(kept[0] == kept[1] && kept[0] != kept[2]);
    CHECK(kept[0] != 0 && kept[0] != (1u << 24) - 1);
}

/* ------------------------------------------------------------------------
 * Disk faults: of one node, by kind, hangs, and failed flushes
 * (decisions/failed-flush-loses-data)
 * --------------------------------------------------------------------- */

#define ALWAYS 1000000u

/* Whether block b of the node's file is all `value` to a reader. */
static bool block_is(const struct vsr_sim *sim, uint32_t node, const char *path,
                     uint32_t b, unsigned char value)
{
    unsigned char got[BLOCK];
    size_t read = 0;

    return vsr_sim_file_read(sim, node, path, b * BLOCK, got, BLOCK, &read) ==
               0 &&
           read == BLOCK && all_bytes(got, BLOCK, value);
}

/* The same of the block's durable copy. */
static bool durable_is(const struct vsr_sim *sim, const char *path, uint32_t b,
                       unsigned char value)
{
    unsigned char got[BLOCK];
    size_t read = 0;

    return vsr_sim_file_read_durable(sim, 0, path, b * BLOCK, got, BLOCK,
                                     &read) == 0 &&
           read == BLOCK && all_bytes(got, BLOCK, value);
}

static int32_t write_block(struct vsr_sim *sim, struct vsr_io_executor ex,
                           int fd, uint32_t b, unsigned char value)
{
    unsigned char bytes[BLOCK];

    fill(bytes, BLOCK, value);
    return write_at(sim, ex, fd, b * BLOCK, bytes, BLOCK);
}

static int32_t fallocate_block(struct vsr_sim *sim, struct vsr_io_executor ex,
                               int fd, uint32_t b)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_FALLOCATE, fd, 0x5F);

    sqe.offset = b * BLOCK;
    sqe.length = BLOCK;
    return run(sim, ex, &sqe).result;
}

static void test_node_disk(void)
{
    struct vsr_sim *sim = make_world(seed, 3, NULL);
    struct vsr_sim_faults world;
    struct vsr_sim_disk_faults own;
    struct vsr_io_executor ex[3];
    int fd[3];

    for (uint32_t i = 0; i < 3; ++i) {
        ex[i] = vsr_sim_executor(sim, i);
        fd[i] = open_at(sim, ex[i], VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
        CHECK(write_block(sim, ex[i], fd[i], 0, 0x11) == (int32_t)BLOCK);
        fsync_dir(sim, ex[i], "/");
        CHECK(fsync_fd(sim, ex[i], fd[i]) == 0);
    }

    /* Node 1 alone fails, with a copy of what it was given. */
    memset(&own, 0, sizeof(own));
    own.error_ppm = ALWAYS;
    vsr_sim_set_node_disk(sim, 1, &own);
    vsr_sim_set_node_disk(sim, 3, &own);
    own.error_ppm = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(write_block(sim, ex[i], fd[i], 0, 0x22) ==
              (i == 1 ? -EIO : (int32_t)BLOCK));
        CHECK(block_is(sim, i, "f", 0, i == 1 ? 0x11 : 0x22));
    }

    /* The world's faults are the others', before and after a restart. */
    memset(&world, 0, sizeof(world));
    world.disk.enospc_ppm = ALWAYS;
    vsr_sim_set_faults(sim, &world);
    CHECK(write_block(sim, ex[0], fd[0], 0, 0x33) == -ENOSPC);
    CHECK(write_block(sim, ex[1], fd[1], 0, 0x33) == -EIO);
    vsr_sim_crash(sim, 1);
    ex[1] = vsr_sim_restart(sim, 1);
    fd[1] = open_at(sim, ex[1], VSR_SIM_ROOT, "f", O_RDWR);
    CHECK(write_block(sim, ex[1], fd[1], 0, 0x33) == -EIO);

    /* Its own disk can also be the only good one. */
    vsr_sim_set_node_disk(sim, 1, &own);
    CHECK(write_block(sim, ex[1], fd[1], 0, 0x44) == (int32_t)BLOCK);
    vsr_sim_set_node_disk(sim, 1, NULL);
    CHECK(write_block(sim, ex[1], fd[1], 0, 0x55) == -ENOSPC);
    memset(&world, 0, sizeof(world));
    vsr_sim_set_faults(sim, &world);

    /* A full disk: what has its blocks is still written. */
    own.capacity_bytes = BLOCK / 2;
    vsr_sim_set_node_disk(sim, 1, &own);
    CHECK(write_block(sim, ex[1], fd[1], 0, 0x66) == (int32_t)BLOCK);
    CHECK(fallocate_block(sim, ex[1], fd[1], 1) == -ENOSPC);
    CHECK(fallocate_block(sim, ex[0], fd[0], 1) == 0);
    own.capacity_bytes = 2 * BLOCK;
    vsr_sim_set_node_disk(sim, 1, &own);
    CHECK(fallocate_block(sim, ex[1], fd[1], 1) == 0);

    /* Latencies, bit rot and what a crash keeps are the node's too. */
    memset(&own, 0, sizeof(own));
    own.latency_min_ns = own.latency_max_ns = 2 * MS;
    own.fsync_min_ns = own.fsync_max_ns = 5 * MS;
    own.bitrot_ppm = ALWAYS;
    own.unsynced_keep_ppm = ALWAYS;
    vsr_sim_set_node_disk(sim, 1, &own);
    for (uint32_t i = 0; i < 2; ++i) {
        uint64_t start = vsr_sim_now(sim);
        unsigned char got[BLOCK];

        CHECK(write_block(sim, ex[i], fd[i], 0, 0x77) == (int32_t)BLOCK);
        CHECK(vsr_sim_now(sim) - start == (i == 1 ? 2 * MS : 0));
        CHECK(read_at(sim, ex[i], fd[i], 0, got, BLOCK) == (int32_t)BLOCK);
        CHECK(all_bytes(got, BLOCK, 0x77) == (i == 0));
        start = vsr_sim_now(sim);
        CHECK(fsync_fd(sim, ex[i], fd[i]) == 0);
        CHECK(vsr_sim_now(sim) - start == (i == 1 ? 5 * MS : 0));
        CHECK(write_block(sim, ex[i], fd[i], 0, 0x88) == (int32_t)BLOCK);
        CHECK(mkdir_at(sim, ex[i], "d") == 0);
        vsr_sim_crash(sim, i);
        CHECK(block_is(sim, i, "f", 0, i == 1 ? 0x88 : 0x77));
    }
    {
        uint32_t count = 0;

        CHECK(vsr_sim_dir_count(sim, 0, "d", &count) == -ENOENT);
        CHECK(vsr_sim_dir_count(sim, 1, "d", &count) == 0);
    }
    vsr_sim_destroy(sim);
}

/* One record of each kind on the file "f" and the names beside it; returns
 * the set of kinds that completed -EIO, each of which must change nothing. */
static uint32_t failing_kinds(struct vsr_sim *sim, struct vsr_io_executor ex,
                              int fd)
{
    static unsigned char bytes[BLOCK];
    struct vsr_io_vec vec = {.base = bytes, .length = BLOCK};
    struct vsr_io_sqe sqe;
    struct statx status;
    uint64_t names[32];
    uint64_t size = 0;
    int32_t results[14];
    uint32_t kinds[14];
    uint32_t count = 0;
    uint32_t failed = 0;

#define RESULT(kind, value)                                                    \
    do {                                                                       \
        kinds[count] = (kind);                                                 \
        results[count++] = (value);                                            \
    } while (0)
    RESULT(VSR_SIM_DISK_READ, read_at(sim, ex, fd, 0, bytes, BLOCK));
    sqe = make_sqe(VSR_IO_SQE_READV, fd, 0x61);
    sqe.addr = &vec;
    sqe.length = 1;
    RESULT(VSR_SIM_DISK_READ, run(sim, ex, &sqe).result);

    fill(bytes, BLOCK, 0x22);
    RESULT(VSR_SIM_DISK_WRITE, write_at(sim, ex, fd, 0, bytes, BLOCK));
    sqe = make_sqe(VSR_IO_SQE_WRITEV, fd, 0x62);
    sqe.addr = &vec;
    sqe.length = 1;
    sqe.offset = BLOCK;
    RESULT(VSR_SIM_DISK_WRITE, run(sim, ex, &sqe).result);
    CHECK(block_is(sim, 0, "f", 0, results[2] < 0 ? 0x11 : 0x22));
    CHECK(block_is(sim, 0, "f", 1, results[3] < 0 ? 0x11 : 0x22));

    RESULT(VSR_SIM_DISK_FALLOCATE, fallocate_block(sim, ex, fd, 2));
    CHECK(vsr_sim_file_size(sim, 0, "f", &size) == 0);
    CHECK(size == (results[4] < 0 ? 2 : 3) * BLOCK);
    RESULT(VSR_SIM_DISK_FSYNC, fsync_fd(sim, ex, fd));

    RESULT(VSR_SIM_DISK_PATH,
           open_at(sim, ex, VSR_SIM_ROOT, "new", O_CREAT | O_RDWR));
    CHECK(missing(sim, "new") == (results[6] < 0));
    RESULT(VSR_SIM_DISK_PATH,
           open_at(sim, ex, VSR_SIM_ROOT, "full", O_RDWR | O_TRUNC));
    CHECK(vsr_sim_file_size(sim, 0, "full", &size) == 0);
    CHECK(size == (results[7] < 0 ? BLOCK : 0));
    RESULT(VSR_SIM_DISK_PATH, mkdir_at(sim, ex, "dir"));
    CHECK(is_dir(sim, "dir") == (results[8] == 0));
    RESULT(VSR_SIM_DISK_PATH, rename_at(sim, ex, "old", "moved"));
    CHECK(missing(sim, "moved") == (results[9] < 0));
    CHECK(missing(sim, "old") == (results[9] == 0));
    RESULT(VSR_SIM_DISK_PATH, unlink_at(sim, ex, "doomed", 0));
    CHECK(missing(sim, "doomed") == (results[10] == 0));
    memset(&status, 0xEE, sizeof(status));
    RESULT(VSR_SIM_DISK_PATH, statx_at(sim, ex, VSR_SIM_ROOT, "f", 0, &status));
    CHECK(all_bytes((const unsigned char *)&status, sizeof(status), 0xEE) ==
          (results[11] < 0));
    memset(names, 0xEE, sizeof(names));
    sqe = list_sqe("/", names, sizeof(names));
    RESULT(VSR_SIM_DISK_PATH, run(sim, ex, &sqe).result);
    CHECK(all_bytes((const unsigned char *)names, sizeof(names), 0xEE) ==
          (results[12] < 0));
#undef RESULT

    for (uint32_t i = 0; i < count; ++i) {
        CHECK(results[i] >= 0 || results[i] == -EIO);
        if (results[i] < 0) {
            failed |= kinds[i];
        }
    }
    /* All the records of a kind fail, or none. */
    for (uint32_t i = 0; i < count; ++i) {
        CHECK((results[i] < 0) == ((failed & kinds[i]) != 0));
    }
    return failed;
}

static void test_error_ops(void)
{
    const uint32_t data = VSR_SIM_DISK_READ | VSR_SIM_DISK_WRITE |
                          VSR_SIM_DISK_FALLOCATE | VSR_SIM_DISK_FSYNC;

    /* Each set of kinds, the empty one included. */
    for (uint32_t ops = 0; ops <= (data | VSR_SIM_DISK_PATH); ++ops) {
        struct vsr_sim *sim = names_world(seed, 0);
        struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
        struct vsr_sim_faults faults;
        int fd;

        put(sim, ex, "f", 2, 0x11);
        put(sim, ex, "full", 1, 0x11);
        put(sim, ex, "old", 1, 0x11);
        put(sim, ex, "doomed", 1, 0x11);
        fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR);
        memset(&faults, 0, sizeof(faults));
        faults.disk.error_ppm = ALWAYS;
        faults.disk.error_ops = ops;
        vsr_sim_set_faults(sim, &faults);
        CHECK(failing_kinds(sim, ex, fd) == (ops == 0 ? data : ops));
        vsr_sim_destroy(sim);
    }
}

/* Submits a WRITE of one block; the bytes must outlive it. */
static void start_write(struct vsr_io_executor ex, int fd, uint32_t b,
                        const unsigned char *bytes, uint64_t user_data)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_WRITE, fd, user_data);

    sqe.offset = b * BLOCK;
    sqe.addr = bytes;
    sqe.length = BLOCK;
    submit(ex, &sqe, 1);
}

static void test_disk_hang(void)
{
    static unsigned char bytes[2][BLOCK];
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_io_executor other;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqes[4];
    int listener;
    int client;
    int server;
    int fd;
    int other_fd;
    uint64_t start;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = faults.disk.latency_max_ns = 2 * MS;
    faults.disk.fsync_min_ns = faults.disk.fsync_max_ns = 10 * MS;
    sim = make_world(seed, 2, &faults);
    ex = vsr_sim_executor(sim, 0);
    other = vsr_sim_executor(sim, 1);
    fill(bytes[0], BLOCK, 0x11);
    fill(bytes[1], BLOCK, 0x22);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
    other_fd = open_at(sim, other, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
    listener = listen_on(sim, other, 1, PORT);
    connect_pair(sim, ex, other, listener, 1, &client, &server);

    /* One record in flight when the hang starts, two that start in it. Alone,
     * they leave nothing to wait for and the clock where it is. */
    start = vsr_sim_now(sim);
    start_write(ex, fd, 0, bytes[0], 0x70);
    vsr_sim_disk_hang(sim, 0, 1);
    vsr_sim_disk_hang(sim, 2, 1);
    sqe = make_sqe(VSR_IO_SQE_MKDIRAT, VSR_SIM_ROOT, 0x71);
    sqe.addr = "d";
    submit(ex, &sqe, 1);
    sqe = make_sqe(VSR_IO_SQE_FSYNC, fd, 0x72);
    submit(ex, &sqe, 1);
    CHECK(vsr_sim_advance(sim) == -1 && vsr_sim_advance(sim) == -1);
    CHECK(vsr_sim_now(sim) == start && vsr_sim_inflight(sim, 0) == 3);

    /* A refusal, the network, timers and the other node's disk go on. */
    sqe = make_sqe(VSR_IO_SQE_FSYNC, 99, 0x73);
    CHECK(run(sim, ex, &sqe).result == -EBADF);
    CHECK(send_bytes(sim, ex, client, "on", 2) == 2);
    CHECK(recv_bytes(sim, other, server, bytes[1], 2) == 2);
    fill(bytes[1], BLOCK, 0x22);
    CHECK(write_block(sim, other, other_fd, 0, 0x33) == (int32_t)BLOCK);
    CHECK(vsr_sim_now(sim) == start + 2 * MS);
    CHECK(timeout_ns(sim, ex, 3 * MS) == -ETIME);
    CHECK(vsr_sim_now(sim) == start + 5 * MS);
    CHECK(vsr_sim_advance(sim) == -1 && reap(ex, cqes, 4) == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 3 && names_in(sim, "/") == 1);

    /* At its end those whose latency has elapsed complete at once, in order,
     * and the FSYNC only when its own has. */
    vsr_sim_disk_hang(sim, 0, 0);
    CHECK(vsr_sim_advance(sim) == 2 && vsr_sim_now(sim) == start + 5 * MS);
    CHECK(reap(ex, cqes, 4) == 2);
    CHECK(cqes[0].user_data == 0x70 && cqes[0].result == (int32_t)BLOCK);
    CHECK(cqes[1].user_data == 0x71 && cqes[1].result == 0);
    CHECK(block_is(sim, 0, "f", 0, 0x11) && is_dir(sim, "d"));
    CHECK(settle(sim) == 1 && vsr_sim_now(sim) == start + 10 * MS);
    CHECK(reap(ex, cqes, 4) == 1);
    CHECK(cqes[0].user_data == 0x72 && cqes[0].result == 0);

    /* A hang that ends before the latency has delays nothing. */
    start = vsr_sim_now(sim);
    start_write(ex, fd, 1, bytes[0], 0x74);
    vsr_sim_disk_hang(sim, 0, 1);
    CHECK(vsr_sim_advance(sim) == -1);
    vsr_sim_disk_hang(sim, 0, 0);
    CHECK(wait_one(sim, ex).result == (int32_t)BLOCK);
    CHECK(vsr_sim_now(sim) == start + 2 * MS);

    /* The faults are those in force when the record completes. */
    vsr_sim_disk_hang(sim, 0, 1);
    start_write(ex, fd, 1, bytes[1], 0x75);
    CHECK(timeout_ns(sim, ex, 3 * MS) == -ETIME);
    faults.disk.error_ppm = ALWAYS;
    vsr_sim_set_node_disk(sim, 0, &faults.disk);
    vsr_sim_disk_hang(sim, 0, 0);
    CHECK(wait_one(sim, ex).result == -EIO && block_is(sim, 0, "f", 1, 0x11));
    vsr_sim_set_node_disk(sim, 0, NULL);
    fsync_dir(sim, ex, "/");

    /* A crash drops the records, and ends the hang. */
    vsr_sim_disk_hang(sim, 0, 1);
    start_write(ex, fd, 1, bytes[1], 0x76);
    CHECK(timeout_ns(sim, ex, 3 * MS) == -ETIME);
    vsr_sim_crash(sim, 0);
    vsr_sim_disk_hang(sim, 0, 0);
    CHECK(settle(sim) == 0);
    ex = vsr_sim_restart(sim, 0);
    vsr_sim_disk_hang(sim, 0, 1);
    vsr_sim_crash(sim, 0);
    ex = vsr_sim_restart(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR);
    CHECK(fd >= 0 && reap(ex, cqes, 4) == 0);
    CHECK(block_is(sim, 0, "f", 1, 0));

    /* A hang from the start of a node, and one the world ends with. */
    vsr_sim_crash(sim, 0);
    vsr_sim_disk_hang(sim, 0, 1);
    ex = vsr_sim_restart(sim, 0);
    sqe = make_sqe(VSR_IO_SQE_MKDIRAT, VSR_SIM_ROOT, 0x77);
    sqe.addr = "late";
    submit(ex, &sqe, 1);
    CHECK(settle(sim) == 0 && missing(sim, "late"));
    vsr_sim_destroy(sim);
}

static void start_read(struct vsr_io_executor ex, int fd, uint32_t b,
                       void *bytes, uint64_t user_data)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_READ, fd, user_data);

    sqe.offset = b * BLOCK;
    sqe.addr = bytes;
    sqe.length = BLOCK;
    submit(ex, &sqe, 1);
}

/* A hang of some kinds of record only. */
static void test_disk_hang_ops(void)
{
    static unsigned char bytes[2][BLOCK];
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqes[4];
    int fd;
    uint64_t start;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = faults.disk.latency_max_ns = 2 * MS;
    faults.disk.fsync_min_ns = faults.disk.fsync_max_ns = 10 * MS;
    sim = make_world(seed, 1, &faults);
    ex = vsr_sim_executor(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
    fsync_dir(sim, ex, "/");
    CHECK(write_block(sim, ex, fd, 0, 0x11) == (int32_t)BLOCK);

    /* A READ hangs; a WRITE and an FSYNC of the same file go on, and the READ
     * is no pending event. */
    start = vsr_sim_now(sim);
    vsr_sim_disk_hang_ops(sim, 0, VSR_SIM_DISK_READ);
    vsr_sim_disk_hang_ops(sim, 1, VSR_SIM_DISK_READ);
    start_read(ex, fd, 0, bytes[0], 0x80);
    CHECK(write_block(sim, ex, fd, 1, 0x22) == (int32_t)BLOCK);
    CHECK(vsr_sim_now(sim) == start + 2 * MS);
    CHECK(fsync_fd(sim, ex, fd) == 0 && vsr_sim_now(sim) == start + 12 * MS);
    CHECK(vsr_sim_advance(sim) == -1 && reap(ex, cqes, 4) == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 1 && block_is(sim, 0, "f", 1, 0x22));

    /* Its end completes the READ, whose latency has elapsed, at once. */
    vsr_sim_disk_hang_ops(sim, 0, 0);
    CHECK(vsr_sim_advance(sim) == 1 && vsr_sim_now(sim) == start + 12 * MS);
    CHECK(reap(ex, cqes, 4) == 1);
    CHECK(cqes[0].user_data == 0x80 && cqes[0].result == (int32_t)BLOCK);
    CHECK(all_bytes(bytes[0], BLOCK, 0x11));

    /* One ended before the latency has elapsed delays nothing. */
    start = vsr_sim_now(sim);
    vsr_sim_disk_hang_ops(sim, 0, VSR_SIM_DISK_READ);
    start_read(ex, fd, 1, bytes[1], 0x81);
    CHECK(vsr_sim_advance(sim) == -1);
    vsr_sim_disk_hang_ops(sim, 0, 0);
    cqes[0] = wait_one(sim, ex);
    CHECK(cqes[0].user_data == 0x81 && cqes[0].result == (int32_t)BLOCK);
    CHECK(vsr_sim_now(sim) == start + 2 * MS &&
          all_bytes(bytes[1], BLOCK, 0x22));

    /* vsr_sim_disk_hang hangs every kind. A new set lets go of the held
     * records whose kind leaves it, and keeps the others; vsr_sim_disk_hang
     * ends a hang that vsr_sim_disk_hang_ops set. */
    start = vsr_sim_now(sim);
    vsr_sim_disk_hang(sim, 0, 1);
    start_read(ex, fd, 0, bytes[0], 0x82);
    start_write(ex, fd, 2, bytes[1], 0x83);
    sqe = make_sqe(VSR_IO_SQE_FSYNC, fd, 0x84);
    submit(ex, &sqe, 1);
    sqe = make_sqe(VSR_IO_SQE_MKDIRAT, VSR_SIM_ROOT, 0x85);
    sqe.addr = "d";
    submit(ex, &sqe, 1);
    CHECK(timeout_ns(sim, ex, 3 * MS) == -ETIME);
    CHECK(vsr_sim_advance(sim) == -1 && vsr_sim_inflight(sim, 0) == 4);
    vsr_sim_disk_hang_ops(sim, 0, VSR_SIM_DISK_READ | VSR_SIM_DISK_FSYNC);
    CHECK(vsr_sim_advance(sim) == 2 && vsr_sim_now(sim) == start + 3 * MS);
    CHECK(reap(ex, cqes, 4) == 2);
    CHECK(cqes[0].user_data == 0x83 && cqes[0].result == (int32_t)BLOCK);
    CHECK(cqes[1].user_data == 0x85 && cqes[1].result == 0);
    vsr_sim_disk_hang_ops(sim, 0, VSR_SIM_DISK_READ);
    CHECK(settle(sim) == 1 && vsr_sim_now(sim) == start + 10 * MS);
    CHECK(reap(ex, cqes, 4) == 1);
    CHECK(cqes[0].user_data == 0x84 && cqes[0].result == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 1);
    vsr_sim_disk_hang(sim, 0, 0);
    CHECK(settle(sim) == 1 && reap(ex, cqes, 4) == 1);
    CHECK(cqes[0].user_data == 0x82 && cqes[0].result == (int32_t)BLOCK);

    /* A crash loses the held records, and ends the hang. */
    vsr_sim_disk_hang_ops(sim, 0, VSR_SIM_DISK_READ);
    start_read(ex, fd, 0, bytes[0], 0x86);
    vsr_sim_crash(sim, 0);
    ex = vsr_sim_restart(sim, 0);
    CHECK(settle(sim) == 0 && reap(ex, cqes, 4) == 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR);
    CHECK(read_at(sim, ex, fd, 0, bytes[0], BLOCK) == (int32_t)BLOCK);

    /* One set while the node is down holds when it restarts. A bad node index
     * changes nothing. */
    vsr_sim_crash(sim, 0);
    vsr_sim_disk_hang_ops(sim, 0, VSR_SIM_DISK_READ);
    vsr_sim_disk_hang_ops(sim, 1, 0);
    ex = vsr_sim_restart(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR);
    CHECK(fd >= 0);
    start_read(ex, fd, 0, bytes[0], 0x87);
    CHECK(write_block(sim, ex, fd, 3, 0x33) == (int32_t)BLOCK);
    CHECK(settle(sim) == 0 && vsr_sim_inflight(sim, 0) == 1);
    vsr_sim_destroy(sim);
}

/* Makes the node's FSYNCs, and nothing else, complete -EIO or not. */
static void fail_fsync(struct vsr_sim *sim, bool fail, uint32_t keep_ppm)
{
    struct vsr_sim_disk_faults faults;

    memset(&faults, 0, sizeof(faults));
    faults.latency_min_ns = faults.latency_max_ns = 1 * MS;
    faults.fsync_min_ns = faults.fsync_max_ns = 5 * MS;
    faults.unsynced_keep_ppm = keep_ppm;
    faults.error_ppm = fail ? ALWAYS : 0;
    faults.error_ops = VSR_SIM_DISK_FSYNC;
    vsr_sim_set_node_disk(sim, 0, &faults);
}

static void start_fsync(struct vsr_io_executor ex, int fd, uint64_t user_data)
{
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_FSYNC, fd, user_data);

    submit(ex, &sqe, 1);
}

/* One file through a failed FSYNC, a good one and a crash. Its blocks: 0 is
 * durable; 1 is durable, then rewritten and lost; 2 is lost; 3 is lost, then
 * written again; 4 is written after the failed FSYNC started; 5 before that,
 * and again after; 6 after both FSYNCs. */
static void failed_fsync(uint32_t keep_ppm)
{
    static unsigned char fresh[2][BLOCK];
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_sim_trace trace;
    struct torn_count count;
    int fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);

    fill(fresh[0], BLOCK, 0x44);
    fill(fresh[1], BLOCK, 0x45);
    memset(&count, 0, sizeof(count));
    trace.ctx = &count;
    trace.event = count_torn;
    vsr_sim_set_trace(sim, &trace);
    fsync_dir(sim, ex, "/");
    CHECK(write_block(sim, ex, fd, 0, 0x10) == (int32_t)BLOCK);
    CHECK(write_block(sim, ex, fd, 1, 0x11) == (int32_t)BLOCK);
    CHECK(fsync_fd(sim, ex, fd) == 0);
    CHECK(write_block(sim, ex, fd, 1, 0x21) == (int32_t)BLOCK);
    CHECK(write_block(sim, ex, fd, 2, 0x22) == (int32_t)BLOCK);
    CHECK(write_block(sim, ex, fd, 3, 0x23) == (int32_t)BLOCK);
    CHECK(write_block(sim, ex, fd, 5, 0x25) == (int32_t)BLOCK);

    fail_fsync(sim, true, keep_ppm);
    start_fsync(ex, fd, 0x90);
    start_write(ex, fd, 4, fresh[0], 0x91);
    start_write(ex, fd, 5, fresh[1], 0x92);
    CHECK(wait_one(sim, ex).result == (int32_t)BLOCK);
    CHECK(wait_one(sim, ex).result == (int32_t)BLOCK);
    CHECK(wait_one(sim, ex).result == -EIO);
    fail_fsync(sim, false, keep_ppm);

    /* Readers see all of it. */
    CHECK(block_is(sim, 0, "f", 1, 0x21) && block_is(sim, 0, "f", 2, 0x22));
    CHECK(block_is(sim, 0, "f", 4, 0x44) && block_is(sim, 0, "f", 5, 0x45));
    CHECK(read_at(sim, ex, fd, 2 * BLOCK, fresh[0], BLOCK) == (int32_t)BLOCK);
    CHECK(all_bytes(fresh[0], BLOCK, 0x22));

    /* The next good FSYNC covers what was written since, and no more. Half
     * a block written again makes the whole block ordinary. */
    fill(fresh[0], BLOCK, 0x23);
    CHECK(write_at(sim, ex, fd, 3 * BLOCK, fresh[0], BLOCK / 2) ==
          (int32_t)BLOCK / 2);
    CHECK(fsync_fd(sim, ex, fd) == 0 && fsync_fd(sim, ex, fd) == 0);
    CHECK(durable_is(sim, "f", 0, 0x10) && durable_is(sim, "f", 1, 0x11));
    CHECK(durable_is(sim, "f", 2, 0) && durable_is(sim, "f", 3, 0x23));
    CHECK(durable_is(sim, "f", 4, 0x44) && durable_is(sim, "f", 5, 0x45));
    CHECK(block_is(sim, 0, "f", 1, 0x21) && block_is(sim, 0, "f", 2, 0x22));

    /* A crash reverts what was lost, whatever it keeps of the rest. */
    CHECK(write_block(sim, ex, fd, 6, 0x66) == (int32_t)BLOCK);
    vsr_sim_crash(sim, 0);
    CHECK(block_is(sim, 0, "f", 1, 0x11) && block_is(sim, 0, "f", 2, 0));
    CHECK(block_is(sim, 0, "f", 3, 0x23) && block_is(sim, 0, "f", 4, 0x44));
    CHECK(block_is(sim, 0, "f", 5, 0x45));
    CHECK(block_is(sim, 0, "f", 6, keep_ppm == ALWAYS ? 0x66 : 0));
    CHECK(count.torn == (keep_ppm == ALWAYS ? 2 : 3));

    /* What was lost is an ordinary block again, once written. */
    ex = vsr_sim_restart(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR);
    CHECK(write_block(sim, ex, fd, 2, 0x72) == (int32_t)BLOCK);
    CHECK(fsync_fd(sim, ex, fd) == 0 && durable_is(sim, "f", 2, 0x72));
    vsr_sim_destroy(sim);
}

/* Two FSYNCs in flight at once, the first of which fails or not. */
static void overlapping_fsyncs(bool first_fails, bool rewritten)
{
    static unsigned char again[BLOCK];
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    int fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);

    fill(again, BLOCK, 0x22);
    CHECK(write_block(sim, ex, fd, 0, 0x11) == (int32_t)BLOCK);
    fail_fsync(sim, first_fails, 0);
    start_fsync(ex, fd, 0x93);
    CHECK(timeout_ns(sim, ex, 1 * MS) == -ETIME);
    start_fsync(ex, fd, 0x94);
    if (rewritten) {
        start_write(ex, fd, 0, again, 0x95);
        CHECK(wait_one(sim, ex).result == (int32_t)BLOCK);
    }
    CHECK(wait_one(sim, ex).result == (first_fails ? -EIO : 0));
    fail_fsync(sim, !first_fails, 0);
    CHECK(wait_one(sim, ex).result == (first_fails ? 0 : -EIO));

    /* The good one doesn't save what the failed one lost, and the failed one
     * doesn't lose what the good one saved. */
    CHECK(durable_is(sim, "f", 0, first_fails ? 0 : 0x11));
    CHECK(block_is(sim, 0, "f", 0, rewritten ? 0x22 : 0x11));
    fail_fsync(sim, false, 0);
    CHECK(fsync_fd(sim, ex, fd) == 0);
    CHECK(durable_is(sim, "f", 0, rewritten ? 0x22 : first_fails ? 0 : 0x11));
    vsr_sim_destroy(sim);
}

static void test_failed_fsync(void)
{
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    int fd;
    int root;

    failed_fsync(0);
    failed_fsync(ALWAYS);
    overlapping_fsyncs(true, false);
    overlapping_fsyncs(true, true);
    overlapping_fsyncs(false, false);
    overlapping_fsyncs(false, true);

    /* Neither a truncation nor a later write is undone by a failure that
     * started before it. */
    sim = make_world(seed, 1, NULL);
    ex = vsr_sim_executor(sim, 0);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
    root = open_at(sim, ex, VSR_SIM_ROOT, "/", O_RDONLY | O_DIRECTORY);
    CHECK(write_block(sim, ex, fd, 1, 0x11) == (int32_t)BLOCK);
    fail_fsync(sim, true, 0);
    start_fsync(ex, fd, 0x96);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR | O_TRUNC) >= 0);
    CHECK(write_block(sim, ex, fd, 0, 0x22) == (int32_t)BLOCK);
    CHECK(wait_one(sim, ex).result == -EIO);

    /* A failed FSYNC of the directory loses no name: the next covers it. */
    CHECK(fsync_fd(sim, ex, root) == -EIO);
    fail_fsync(sim, false, 0);
    CHECK(fsync_fd(sim, ex, fd) == 0 && fsync_fd(sim, ex, root) == 0);
    vsr_sim_crash(sim, 0);
    CHECK(holds(sim, "f", 1, 0x22));
    vsr_sim_destroy(sim);

    /* Until then the name is at risk, at the rate of the others. */
    sim = make_world(seed, 1, NULL);
    ex = vsr_sim_executor(sim, 0);
    root = open_at(sim, ex, VSR_SIM_ROOT, "/", O_RDONLY | O_DIRECTORY);
    fail_fsync(sim, true, ALWAYS);
    CHECK(mkdir_at(sim, ex, "d") == 0 && fsync_fd(sim, ex, root) == -EIO);
    vsr_sim_crash(sim, 0);
    CHECK(is_dir(sim, "d"));
    vsr_sim_destroy(sim);
}

/* The draws of a seed. Returns the generator's next value after the same
 * records under the given faults, as the world's or as the node's own. */
static uint64_t next_draw(const struct vsr_sim_disk_faults *faults, bool own)
{
    struct vsr_sim *sim = names_world(seed, 0);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_sim_faults world;
    unsigned char got[BLOCK];
    uint64_t value;
    int fd;

    put(sim, ex, "f", 1, 0x11);
    fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_RDWR);
    memset(&world, 0, sizeof(world));
    if (own) {
        vsr_sim_set_node_disk(sim, 0, faults);
    } else {
        world.disk = *faults;
        vsr_sim_set_faults(sim, &world);
    }
    (void)read_at(sim, ex, fd, 0, got, BLOCK);
    (void)write_block(sim, ex, fd, 0, 0x22);
    (void)fallocate_block(sim, ex, fd, 1);
    CHECK(mkdir_at(sim, ex, "d") == 0 && names_in(sim, "/") == 2);
    value = vsr_sim_random(sim);
    vsr_sim_destroy(sim);
    return value;
}

static void test_disk_draws(void)
{
    struct vsr_sim_disk_faults faults;
    struct vsr_sim *twin = names_world(seed, 0);
    uint64_t undrawn = vsr_sim_random(twin);
    uint64_t drawn;

    /* A kind that isn't named draws nothing, nor does a path record of
     * itself: three data records drew three times. */
    memset(&faults, 0, sizeof(faults));
    CHECK(next_draw(&faults, false) == undrawn);
    faults.error_ppm = 500000;
    faults.error_ops = VSR_SIM_DISK_FSYNC;
    CHECK(next_draw(&faults, false) == undrawn);
    vsr_sim_destroy(twin);
    twin = names_world(seed, 0);
    for (uint32_t i = 0; i < 3; ++i) {
        (void)vsr_sim_random_below(twin, 1000000);
    }
    drawn = vsr_sim_random(twin);
    vsr_sim_destroy(twin);
    faults.error_ops = 0;
    CHECK(drawn != undrawn && next_draw(&faults, false) == drawn);

    /* The same faults draw the same as a node's own. */
    CHECK(next_draw(&faults, true) == drawn);
}

/* ------------------------------------------------------------------------
 * Directories and inspection
 * --------------------------------------------------------------------- */

static void test_directories(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct statx info;
    char name[VSR_SIM_NAME_BYTES];
    unsigned char got[16];
    uint64_t size = 0;
    uint32_t count = 0;
    size_t read = 0;
    int first;
    int second;
    int dir;

    CHECK(mkdir_at(sim, ex, "d") == 0);
    CHECK(mkdir_at(sim, ex, "d") == -EEXIST);
    CHECK(mkdir_at(sim, ex, "missing/d") == -ENOENT);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "d/f", O_RDWR) == -ENOENT);
    first = open_at(sim, ex, VSR_SIM_ROOT, "d/f", O_CREAT | O_EXCL | O_RDWR);
    CHECK(first >= 0);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "d/f", O_CREAT | O_EXCL | O_RDWR) ==
          -EEXIST);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "d/f", O_RDONLY | O_DIRECTORY) ==
          -ENOTDIR);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "d", O_RDWR) == -EISDIR);
    CHECK(write_at(sim, ex, first, 0, "first", 5) == 5);

    /* Rename: the old name is gone, the new one has the data. */
    CHECK(rename_at(sim, ex, "d/f", "d/g") == 0);
    CHECK(vsr_sim_file_size(sim, 0, "d/f", &size) == -ENOENT);
    CHECK(vsr_sim_file_size(sim, 0, "d/g", &size) == 0 && size == 5);
    CHECK(rename_at(sim, ex, "d/f", "d/h") == -ENOENT);

    /* Atomic replace: the replaced file's open descriptor keeps its
     * data; the name now reads the other file. */
    second = open_at(sim, ex, VSR_SIM_ROOT, "d/h", O_CREAT | O_EXCL | O_RDWR);
    CHECK(second >= 0);
    CHECK(write_at(sim, ex, second, 0, "second!", 7) == 7);
    CHECK(rename_at(sim, ex, "d/h", "d/g") == 0);
    CHECK(vsr_sim_dir_count(sim, 0, "d", &count) == 0 && count == 1);
    CHECK(vsr_sim_file_read(sim, 0, "d/g", 0, got, sizeof(got), &read) == 0);
    CHECK(read == 7 && memcmp(got, "second!", 7) == 0);
    CHECK(read_at(sim, ex, first, 0, got, sizeof(got)) == 5);
    CHECK(memcmp(got, "first", 5) == 0);
    CHECK(write_at(sim, ex, first, 5, "+", 1) == 1);
    CHECK(read_at(sim, ex, first, 0, got, sizeof(got)) == 6);
    CHECK(close_fd(sim, ex, first) == 0);

    /* Unlink: the name goes, the open descriptor keeps the data. */
    CHECK(unlink_at(sim, ex, "d/g", 0) == 0);
    CHECK(unlink_at(sim, ex, "d/g", 0) == -ENOENT);
    CHECK(vsr_sim_dir_count(sim, 0, "d", &count) == 0 && count == 0);
    CHECK(read_at(sim, ex, second, 0, got, sizeof(got)) == 7);
    CHECK(unlink_at(sim, ex, "d", 0) == -EISDIR);
    CHECK(unlink_at(sim, ex, "d", AT_REMOVEDIR) == 0);
    CHECK(vsr_sim_dir_count(sim, 0, "d", &count) == -ENOENT);
    CHECK(close_fd(sim, ex, second) == 0);

    /* A directory descriptor as the base of relative paths; statx. */
    CHECK(mkdir_at(sim, ex, "e") == 0);
    dir = open_at(sim, ex, VSR_SIM_ROOT, "e", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    first = open_at(sim, ex, dir, "x", O_CREAT | O_RDWR);
    CHECK(first >= 0);
    CHECK(write_at(sim, ex, first, 0, "0123456789", 10) == 10);
    CHECK(vsr_sim_file_size(sim, 0, "e/x", &size) == 0 && size == 10);
    CHECK(statx_at(sim, ex, dir, "x", 0, &info) == 0);
    CHECK(S_ISREG(info.stx_mode) && info.stx_size == 10);
    CHECK((info.stx_mode & 07777) == 0644 && info.stx_blksize == BLOCK);
    CHECK(statx_at(sim, ex, VSR_SIM_ROOT, "e", 0, &info) == 0);
    CHECK(S_ISDIR(info.stx_mode) && (info.stx_mode & 07777) == 0755);
    CHECK(statx_at(sim, ex, first, "", AT_EMPTY_PATH, &info) == 0);
    CHECK(S_ISREG(info.stx_mode) && info.stx_size == 10);
    CHECK(statx_at(sim, ex, dir, "y", 0, &info) == -ENOENT);
    CHECK(unlink_at(sim, ex, "e", AT_REMOVEDIR) == -ENOTEMPTY);
    CHECK(rename_at(sim, ex, "e/x", "e") == -EISDIR);
    CHECK(rename_at(sim, ex, "e", "e/x") == -EINVAL); /* Into itself. */
    CHECK(mkdir_at(sim, ex, "e/sub") == 0);
    CHECK(rename_at(sim, ex, "e/sub", "e/x") == -ENOTDIR);
    CHECK(rename_at(sim, ex, "e/sub", "e/sub") == 0);
    CHECK(unlink_at(sim, ex, "e/sub", AT_REMOVEDIR) == 0);
    CHECK(close_fd(sim, ex, first) == 0);
    CHECK(close_fd(sim, ex, dir) == 0);

    /* Listing is sorted by name and reports sizes. */
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "e/c", O_CREAT | O_RDWR) >= 0);
    CHECK(open_at(sim, ex, VSR_SIM_ROOT, "e/a", O_CREAT | O_RDWR) >= 0);
    CHECK(vsr_sim_dir_count(sim, 0, "e", &count) == 0 && count == 3);
    CHECK(vsr_sim_dir_entry(sim, 0, "e", 0, name, sizeof(name), &size) == 0);
    CHECK(strcmp(name, "a") == 0 && size == 0);
    CHECK(vsr_sim_dir_entry(sim, 0, "e", 1, name, sizeof(name), &size) == 0);
    CHECK(strcmp(name, "c") == 0);
    CHECK(vsr_sim_dir_entry(sim, 0, "e", 2, name, sizeof(name), &size) == 0);
    CHECK(strcmp(name, "x") == 0 && size == 10);
    CHECK(vsr_sim_dir_entry(sim, 0, "e", 3, name, sizeof(name), &size) ==
          -ENOENT);
    CHECK(vsr_sim_dir_count(sim, 0, "/", &count) == 0 && count == 1);
    CHECK(vsr_sim_dir_entry(sim, 0, "/", 0, name, sizeof(name), &size) == 0);
    CHECK(strcmp(name, "e") == 0);

    /* Reads: short at the end, empty past it, the same through both. */
    CHECK(vsr_sim_file_read(sim, 0, "e/x", 8, got, sizeof(got), &read) == 0);
    CHECK(read == 2 && memcmp(got, "89", 2) == 0);
    CHECK(vsr_sim_file_read(sim, 0, "e/x", 10, got, sizeof(got), &read) == 0);
    CHECK(read == 0);
    CHECK(vsr_sim_file_read(sim, 0, "e/x", 0, got, 0, &read) == 0 && read == 0);

    /* Corruption flips bytes in place; a dirty block's corruption is not
     * durable, a synced block's is. */
    CHECK(vsr_sim_file_corrupt(sim, 0, "e/x", 2, 3) == 0);
    CHECK(vsr_sim_file_read(sim, 0, "e/x", 0, got, sizeof(got), &read) == 0);
    CHECK(read == 10 && got[1] == '1' && got[2] == (unsigned char)~'2' &&
          got[4] == (unsigned char)~'4' && got[5] == '5');
    CHECK(vsr_sim_file_read_durable(sim, 0, "e/x", 0, got, sizeof(got),
                                    &read) == 0);
    CHECK(read == 10 && all_bytes(got, 10, 0));
    first = open_at(sim, ex, VSR_SIM_ROOT, "e/x", O_RDWR);
    CHECK(read_at(sim, ex, first, 0, got, sizeof(got)) == 10);
    CHECK(got[2] == (unsigned char)~'2' && got[3] == (unsigned char)~'3');
    CHECK(fsync_fd(sim, ex, first) == 0);
    CHECK(vsr_sim_file_corrupt(sim, 0, "e/x", 0, 1) == 0);
    CHECK(vsr_sim_file_read_durable(sim, 0, "e/x", 0, got, sizeof(got),
                                    &read) == 0);
    CHECK(read == 10 && got[0] == (unsigned char)~'0' && got[1] == '1');
    CHECK(vsr_sim_file_corrupt(sim, 0, "e/x", 100, 1) == 0);
    CHECK(close_fd(sim, ex, first) == 0);
    vsr_sim_destroy(sim);
}

/* GETDENTS (decisions/directory-listing) shows the names its completion
 * finds, not those of its submission, and after a crash those the crash
 * left. */
static void test_listing(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;
    uint64_t buffer[64];

    memset(&faults, 0, sizeof(faults)); /* A crash keeps nothing unsynced. */
    sim = make_world(seed, 1, &faults);
    ex = vsr_sim_executor(sim, 0);
    CHECK(lists(sim, ex, "/", ""));
    put(sim, ex, "a", 0, 0);
    put(sim, ex, "b", 0, 0);

    /* A rename and an unlink submitted after the listing, and done before
     * its latency elapses, are in it; a later create is not. */
    faults.disk.latency_min_ns = 10 * MS;
    faults.disk.latency_max_ns = 10 * MS;
    vsr_sim_set_faults(sim, &faults);
    sqe = list_sqe("/", buffer, sizeof(buffer));
    submit(ex, &sqe, 1);
    faults.disk.latency_min_ns = 2 * MS;
    faults.disk.latency_max_ns = 2 * MS;
    vsr_sim_set_faults(sim, &faults);
    CHECK(rename_at(sim, ex, "a", "c") == 0);
    CHECK(unlink_at(sim, ex, "b", 0) == 0);
    faults.disk.latency_min_ns = 10 * MS;
    faults.disk.latency_max_ns = 10 * MS;
    vsr_sim_set_faults(sim, &faults);
    sqe = make_sqe(VSR_IO_SQE_MKDIRAT, VSR_SIM_ROOT, 0x61);
    sqe.addr = "d";
    sqe.length = 0755;
    submit(ex, &sqe, 1);
    cqe = wait_one(sim, ex);
    CHECK(cqe.user_data == 0x60 && listed(buffer, cqe.result, "c "));
    cqe = wait_one(sim, ex);
    CHECK(cqe.user_data == 0x61 && cqe.result == 0);
    CHECK(lists(sim, ex, "/", "c d "));

    /* A crash undoes a create and a rename that no fsync covers. */
    fsync_dir(sim, ex, "/");
    put(sim, ex, "e", 0, 0);
    CHECK(rename_at(sim, ex, "c", "f") == 0);
    CHECK(lists(sim, ex, "/", "d e f "));
    vsr_sim_crash(sim, 0);
    ex = vsr_sim_restart(sim, 0);
    CHECK(lists(sim, ex, "/", "c d "));

    sqe = list_sqe("/", NULL, 4096);
    CHECK(run(sim, ex, &sqe).result == -EFAULT);
    vsr_sim_destroy(sim);
}

/* ------------------------------------------------------------------------
 * Reproducibility: a fault-heavy scenario hashed through the trace
 * --------------------------------------------------------------------- */

#define SCENARIO_STEPS 1500u
#define SCENARIO_MESSAGES 12u
#define STAGE_SLOTS 64u

#define SCENARIO_BATCH 64u

enum scenario_tag {
    TAG_ACCEPT = 1,
    TAG_RECV,
    TAG_SEND,
    TAG_TIMER,
    TAG_WRITE,
    TAG_FSYNC,
    TAG_SOCKET,
    TAG_CONNECT,
    TAG_CLOSE,
    TAG_OTHER
};

struct trace_hash {
    uint64_t hash;
    uint64_t count;
    uint64_t kinds[VSR_SIM_TRACE_CLOCK + 1];
};

static void hash_event(void *ctx, const struct vsr_sim_trace_event *event)
{
    struct trace_hash *hash = ctx;
    const uint64_t words[] = {event->kind,      event->node,
                              event->peer,      event->opcode,
                              event->user_data, (uint64_t)event->result,
                              event->bytes,     event->now_ns};

    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        for (unsigned shift = 0; shift < 64; shift += 8) {
            hash->hash ^= (words[i] >> shift) & 0xffu;
            hash->hash *= UINT64_C(1099511628211);
        }
    }
    ++hash->count;
    if (event->kind <= VSR_SIM_TRACE_CLOCK) {
        ++hash->kinds[event->kind];
    }
}

/* The server: accepts one connection at a time, receives through an
 * incremental ring, appends what arrives to a file, fsyncs every fourth
 * write, and re-arms after every termination. */
struct scenario_server {
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    int listener;
    int conn;
    int file;
    uint64_t offset;
    uint32_t writes;
    uint32_t staged; /* WRITEs in flight. */
    unsigned char buffers[4][256];
    uint32_t delivered[4]; /* Bytes delivered from each buffer so far. */
    unsigned char stage[STAGE_SLOTS][256];
    bool stage_used[STAGE_SLOTS];
    struct vsr_io_sqe batch[SCENARIO_BATCH];
    uint32_t batch_count;
};

/* The client: connects, sends messages of random sizes (every other one
 * zero-copy), closes, waits, and connects again; on any failure it closes
 * and retries after a timer. Every step is a record whose completion
 * drives the next, so the harness loop is the only place that reaps. */
struct scenario_client {
    struct vsr_sim *sim;
    struct vsr_io_executor ex;
    struct vsr_io_address address;
    int socket;
    uint32_t sent;
    uint32_t outstanding; /* SEND records not yet fully completed. */
    unsigned char message[4][512];
    struct vsr_io_sqe batch[SCENARIO_BATCH];
    uint32_t batch_count;
};

static _Alignas(4096) unsigned char scenario_ring[4096];

static struct vsr_io_sqe *batch_next(struct vsr_io_sqe *batch, uint32_t *count,
                                     uint8_t opcode, int32_t fd,
                                     uint64_t user_data)
{
    struct vsr_io_sqe *sqe;

    CHECK(*count < SCENARIO_BATCH);
    sqe = &batch[(*count)++];
    *sqe = make_sqe(opcode, fd, user_data);
    return sqe;
}

static void server_setup(struct scenario_server *server)
{
    struct vsr_sim *sim = server->sim;
    struct vsr_io_region memory = {.base = scenario_ring,
                                   .size = sizeof(scenario_ring)};
    struct vsr_io_buffer buffers[4];
    struct vsr_io_sqe *sqe;
    uint64_t size = 0;
    int directory;

    server->conn = -1;
    server->staged = 0;
    server->writes = 0;
    server->batch_count = 0;
    memset(server->stage_used, 0, sizeof(server->stage_used));
    memset(server->delivered, 0, sizeof(server->delivered));
    server->file =
        open_at(sim, server->ex, VSR_SIM_ROOT, "log", O_CREAT | O_RDWR);
    CHECK(server->file >= 0);
    CHECK(vsr_sim_file_size(sim, 1, "log", &size) == 0);
    server->offset = size;
    /* The crash must tear the log, not lose it. */
    directory =
        open_at(sim, server->ex, VSR_SIM_ROOT, "/", O_RDONLY | O_DIRECTORY);
    CHECK(directory >= 0);
    while (fsync_fd(sim, server->ex, directory) != 0) {
        /* error_ppm: nothing is covered, try again. */
    }
    CHECK(close_fd(sim, server->ex, directory) == 0);
    server->listener = listen_on(sim, server->ex, 1, PORT);
    CHECK(server->ex.ops->buffer_ring(server->ex.ctx, 1, 4,
                                      VSR_IO_BUFFER_RING_INCREMENTAL,
                                      &memory) == 0);
    for (uint32_t i = 0; i < 4; ++i) {
        buffers[i].base = server->buffers[i];
        buffers[i].length = sizeof(server->buffers[i]);
        buffers[i].id = (uint16_t)i;
        buffers[i].reserved = 0;
    }
    CHECK(server->ex.ops->provide(server->ex.ctx, 1, buffers, 4) == 0);
    sqe = batch_next(server->batch, &server->batch_count, VSR_IO_SQE_ACCEPT,
                     server->listener, VSR_IO_USER_DATA(TAG_ACCEPT, 0));
    sqe->op_flags = VSR_IO_ACCEPT_MULTISHOT;
}

static void server_arm_recv(struct scenario_server *server)
{
    struct vsr_io_sqe *sqe =
        batch_next(server->batch, &server->batch_count, VSR_IO_SQE_RECV,
                   server->conn, VSR_IO_USER_DATA(TAG_RECV, 0));

    sqe->flags = VSR_IO_SQE_BUFFER_SELECT;
    sqe->buffer_group = 1;
    sqe->op_flags = VSR_IO_RECV_MULTISHOT;
}

static void server_complete(struct scenario_server *server,
                            const struct vsr_io_cqe *cqe)
{
    struct vsr_io_sqe *sqe;
    uint64_t value = cqe->user_data & ((UINT64_C(1) << 56) - 1);

    switch (VSR_IO_OWNER(cqe->user_data)) {
    case TAG_ACCEPT:
        if (cqe->result >= 0) {
            if (server->conn < 0) {
                server->conn = cqe->result;
                server_arm_recv(server);
            } else {
                (void)batch_next(server->batch, &server->batch_count,
                                 VSR_IO_SQE_CLOSE, cqe->result,
                                 VSR_IO_USER_DATA(TAG_CLOSE, 0));
            }
        }
        if ((cqe->flags & VSR_IO_CQE_MORE) == 0) {
            sqe = batch_next(server->batch, &server->batch_count,
                             VSR_IO_SQE_ACCEPT, server->listener,
                             VSR_IO_USER_DATA(TAG_ACCEPT, 0));
            sqe->op_flags = VSR_IO_ACCEPT_MULTISHOT;
        }
        break;
    case TAG_RECV:
        if (cqe->result > 0) {
            uint32_t slot = STAGE_SLOTS;
            uint32_t id = cqe->buffer_id;
            const unsigned char *source;

            /* The bytes landed after what the buffer delivered before:
             * BUFFER_MORE keeps it at the head with its prefix consumed. */
            CHECK((cqe->flags & VSR_IO_CQE_BUFFER) != 0 && id < 4);
            CHECK(server->delivered[id] + (uint32_t)cqe->result <= 256);
            source = server->buffers[id] + server->delivered[id];
            server->delivered[id] += (uint32_t)cqe->result;
            for (uint32_t i = 0; i < STAGE_SLOTS; ++i) {
                if (!server->stage_used[i]) {
                    slot = i;
                    break;
                }
            }
            if (slot < STAGE_SLOTS) {
                uint32_t length = (uint32_t)cqe->result;

                server->stage_used[slot] = true;
                memcpy(server->stage[slot], source, length);
                sqe = batch_next(server->batch, &server->batch_count,
                                 VSR_IO_SQE_WRITE, server->file,
                                 VSR_IO_USER_DATA(TAG_WRITE, slot));
                sqe->addr = server->stage[slot];
                sqe->length = length;
                sqe->offset = server->offset;
                server->offset += length;
                ++server->staged;
                if (++server->writes % 4 == 0) {
                    (void)batch_next(server->batch, &server->batch_count,
                                     VSR_IO_SQE_FSYNC, server->file,
                                     VSR_IO_USER_DATA(TAG_FSYNC, 0));
                }
            }
            if ((cqe->flags & VSR_IO_CQE_BUFFER_MORE) == 0) {
                struct vsr_io_buffer buffer = {.base = server->buffers[id],
                                               .length =
                                                   sizeof(server->buffers[0]),
                                               .id = (uint16_t)id};

                /* The buffer left the ring: ours again, and back it goes. */
                server->delivered[id] = 0;
                CHECK(server->ex.ops->provide(server->ex.ctx, 1, &buffer, 1) ==
                      0);
            }
        }
        if ((cqe->flags & VSR_IO_CQE_MORE) == 0) {
            if (cqe->result == -ENOBUFS) {
                server_arm_recv(server);
            } else {
                (void)batch_next(server->batch, &server->batch_count,
                                 VSR_IO_SQE_CLOSE, server->conn,
                                 VSR_IO_USER_DATA(TAG_CLOSE, 0));
                server->conn = -1;
            }
        }
        break;
    case TAG_WRITE:
        CHECK(value < STAGE_SLOTS && server->stage_used[value]);
        server->stage_used[value] = false;
        --server->staged;
        break;
    default:
        break;
    }
}

/* Step one: a socket; its completion submits the CONNECT. */
static void client_connect(struct scenario_client *client)
{
    struct vsr_io_sqe *sqe =
        batch_next(client->batch, &client->batch_count, VSR_IO_SQE_SOCKET, -1,
                   VSR_IO_USER_DATA(TAG_SOCKET, 0));

    sqe->length = AF_INET;
    sqe->op_flags = SOCK_STREAM;
    client->sent = 0;
}

static void client_send(struct scenario_client *client)
{
    struct vsr_io_sqe *sqe =
        batch_next(client->batch, &client->batch_count, VSR_IO_SQE_SEND,
                   client->socket, VSR_IO_USER_DATA(TAG_SEND, client->sent));
    uint32_t length = 1 + (uint32_t)vsr_sim_random_below(client->sim, 400);
    unsigned char *message = client->message[client->sent % 4];

    fill(message, sizeof(client->message[0]),
         (unsigned char)(0x10 + client->sent));
    sqe->addr = message;
    sqe->length = length;
    if (client->sent % 2 == 1) {
        sqe->op_flags = VSR_IO_SEND_ZERO_COPY;
    }
    ++client->sent;
    ++client->outstanding;
}

static void client_retry(struct scenario_client *client, uint64_t delay_ns)
{
    struct vsr_io_sqe *sqe;

    if (client->socket >= 0) {
        (void)batch_next(client->batch, &client->batch_count, VSR_IO_SQE_CLOSE,
                         client->socket, VSR_IO_USER_DATA(TAG_CLOSE, 0));
        client->socket = -1;
    }
    sqe = batch_next(client->batch, &client->batch_count, VSR_IO_SQE_TIMEOUT,
                     -1, VSR_IO_USER_DATA(TAG_TIMER, 0));
    sqe->offset = delay_ns;
}

static void client_complete(struct scenario_client *client,
                            const struct vsr_io_cqe *cqe)
{
    struct vsr_io_sqe *sqe;

    switch (VSR_IO_OWNER(cqe->user_data)) {
    case TAG_SOCKET:
        CHECK(cqe->result >= 0 && client->socket < 0);
        client->socket = cqe->result;
        /* The address is copied at submission. */
        sqe =
            batch_next(client->batch, &client->batch_count, VSR_IO_SQE_CONNECT,
                       client->socket, VSR_IO_USER_DATA(TAG_CONNECT, 0));
        sqe->addr = &client->address.sockaddr;
        sqe->length = client->address.length;
        break;
    case TAG_CONNECT:
        if (cqe->result == 0) {
            client_send(client);
        } else {
            client_retry(client, 30 * MS);
        }
        break;
    case TAG_SEND:
        /* A zero-copy send is done at its NOTIF, any other at its result;
         * a failed send drops the connection but its NOTIF still comes. */
        if ((cqe->flags & VSR_IO_CQE_NOTIF) != 0 ||
            (cqe->flags & VSR_IO_CQE_MORE) == 0) {
            CHECK(client->outstanding > 0);
            --client->outstanding;
        }
        if ((cqe->flags & VSR_IO_CQE_NOTIF) == 0 && cqe->result < 0) {
            client_retry(client, 20 * MS);
        }
        if (client->outstanding > 0 || client->socket < 0) {
            return;
        }
        if (client->sent < SCENARIO_MESSAGES) {
            client_send(client);
        } else {
            client_retry(client, 40 * MS);
        }
        break;
    case TAG_TIMER:
        client_connect(client);
        break;
    default:
        break;
    }
}

static uint64_t run_scenario(uint64_t scenario_seed, struct trace_hash *hash)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_sim_trace trace;
    struct scenario_server *server = calloc(1, sizeof(*server));
    struct scenario_client *client = calloc(1, sizeof(*client));
    struct vsr_io_cqe cqes[16];

    CHECK(server != NULL && client != NULL);
    memset(&faults, 0, sizeof(faults));
    faults.network.drop_ppm = 150000;
    faults.network.corrupt_ppm = 200000;
    faults.network.reset_ppm = 50000;
    faults.network.split_ppm = 500000;
    faults.network.delay_min_ns = 1 * MS;
    faults.network.delay_max_ns = 8 * MS;
    faults.network.stall_reset_ns = 40 * MS;
    faults.network.connect_timeout_ns = 60 * MS;
    faults.disk.latency_min_ns = 1 * MS;
    faults.disk.latency_max_ns = 4 * MS;
    faults.disk.fsync_min_ns = 2 * MS;
    faults.disk.fsync_max_ns = 6 * MS;
    faults.disk.bitrot_ppm = 300000;
    faults.disk.error_ppm = 100000;
    faults.disk.enospc_ppm = 50000;
    faults.disk.unsynced_keep_ppm = 500000;
    faults.clock.offset_max_ns = 100 * MS;
    faults.clock.jitter_max_ns = 2 * MS;
    memset(hash, 0, sizeof(*hash));
    trace.ctx = hash;
    trace.event = hash_event;
    sim = make_world(scenario_seed, 2, &faults);
    vsr_sim_set_trace(sim, &trace);
    server->sim = sim;
    server->ex = vsr_sim_executor(sim, 1);
    client->sim = sim;
    client->ex = vsr_sim_executor(sim, 0);
    client->address = vsr_sim_address(sim, 1, PORT);
    client->socket = -1;
    server_setup(server);
    client_connect(client);

    for (uint32_t step = 0; step < SCENARIO_STEPS; ++step) {
        if (step == 300) {
            vsr_sim_crash(sim, 1);
        } else if (step == 340) {
            server->ex = vsr_sim_restart(sim, 1);
            CHECK(server->ex.ops != NULL);
            server_setup(server);
            /* Bit rot: a read of the recovered file through the executor
             * (its result, bytes or -EIO, is part of the trace). */
            (void)read_at(sim, server->ex, server->file, 0, server->stage[0],
                          sizeof(server->stage[0]));
        } else if (step == 600) {
            vsr_sim_partition(sim, 0, 1, 1);
        } else if (step == 700) {
            vsr_sim_partition(sim, 0, 1, 0);
        } else if (step == 900) {
            vsr_sim_reset(sim, 0, 1);
        } else if (step == 1000) {
            vsr_sim_crash(sim, 0);
        } else if (step == 1020) {
            client->ex = vsr_sim_restart(sim, 0);
            CHECK(client->ex.ops != NULL);
            client->socket = -1;
            client->outstanding = 0;
            client->batch_count = 0;
            client_connect(client);
        }
        if (vsr_sim_alive(sim, 1) && vsr_sim_ready(sim, 1)) {
            uint32_t count = reap(server->ex, cqes, 16);

            for (uint32_t i = 0; i < count; ++i) {
                server_complete(server, &cqes[i]);
            }
            CHECK(server->ex.ops->submit_and_wait(server->ex.ctx, server->batch,
                                                  server->batch_count, NULL, 1,
                                                  0, VSR_NO_DEADLINE) == 0);
            server->batch_count = 0;
        }
        if (vsr_sim_alive(sim, 0) && vsr_sim_ready(sim, 0)) {
            uint32_t count = reap(client->ex, cqes, 16);

            for (uint32_t i = 0; i < count; ++i) {
                client_complete(client, &cqes[i]);
            }
            CHECK(client->ex.ops->submit_and_wait(client->ex.ctx, client->batch,
                                                  client->batch_count, NULL, 1,
                                                  0, VSR_NO_DEADLINE) == 0);
            client->batch_count = 0;
        }
        (void)vsr_sim_advance(sim);
    }
    {
        uint64_t now = vsr_sim_now(sim);

        vsr_sim_destroy(sim);
        free(server);
        free(client);
        return now;
    }
}

static void test_reproducibility(void)
{
    struct trace_hash first;
    struct trace_hash second;
    struct trace_hash other;
    uint64_t end_first = run_scenario(seed, &first);
    uint64_t end_second = run_scenario(seed, &second);

    CHECK(first.count == second.count && first.hash == second.hash);
    CHECK(end_first == end_second);
    CHECK(first.kinds[VSR_SIM_TRACE_DELIVER] > 0);
    CHECK(first.kinds[VSR_SIM_TRACE_DROP] > 0);
    CHECK(first.kinds[VSR_SIM_TRACE_COMPLETE] > 0);
    CHECK(first.kinds[VSR_SIM_TRACE_CRASH] == 2);
    CHECK(first.kinds[VSR_SIM_TRACE_RESTART] == 2);
    CHECK(first.kinds[VSR_SIM_TRACE_CLOCK] > 0);
    printf("sim_world scenario: %" PRIu64 " events, %" PRIu64
           " deliveries, %" PRIu64 " drops, %" PRIu64 " corruptions, %" PRIu64
           " resets, %" PRIu64 " torn, %" PRIu64 " bitrot, ends at %" PRIu64
           " ns\n",
           first.count, first.kinds[VSR_SIM_TRACE_DELIVER],
           first.kinds[VSR_SIM_TRACE_DROP], first.kinds[VSR_SIM_TRACE_CORRUPT],
           first.kinds[VSR_SIM_TRACE_RESET], first.kinds[VSR_SIM_TRACE_TORN],
           first.kinds[VSR_SIM_TRACE_BITROT], end_first);
    (void)run_scenario(seed + 1, &other);
    CHECK(other.hash != first.hash);
}

/* ------------------------------------------------------------------------
 * Aborts: ownership violations and stale handles, in a forked child
 * --------------------------------------------------------------------- */

static void expect_abort(void (*body)(void))
{
    pid_t pid = fork();
    int status = 0;

    CHECK(pid >= 0);
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);

        if (null >= 0) {
            (void)dup2(null, STDERR_FILENO);
            (void)close(null);
        }
        body();
        _exit(0); /* Returning is the failure the parent detects. */
    }
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}

static struct vsr_sim_faults slow_faults(void)
{
    struct vsr_sim_faults faults;

    memset(&faults, 0, sizeof(faults));
    faults.disk.latency_min_ns = 5 * MS;
    faults.disk.latency_max_ns = 5 * MS;
    faults.network.delay_min_ns = 5 * MS;
    faults.network.delay_max_ns = 5 * MS;
    return faults;
}

static unsigned char abort_buffer[BLOCK];

/* A WRITE's bytes change before its completion. */
static void body_write_changed(void)
{
    struct vsr_sim_faults faults = slow_faults();
    struct vsr_sim *sim = make_world(seed, 1, &faults);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    int fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_WRITE, fd, 0x90);

    sqe.addr = abort_buffer;
    sqe.length = sizeof(abort_buffer);
    submit(ex, &sqe, 1);
    abort_buffer[7] ^= 1;
    (void)wait_one(sim, ex);
}

/* The same, cut short by a crash: the crash verifies too. */
static void body_write_changed_crash(void)
{
    struct vsr_sim_faults faults = slow_faults();
    struct vsr_sim *sim = make_world(seed, 1, &faults);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    int fd = open_at(sim, ex, VSR_SIM_ROOT, "f", O_CREAT | O_RDWR);
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_WRITE, fd, 0x91);

    sqe.addr = abort_buffer;
    sqe.length = sizeof(abort_buffer);
    submit(ex, &sqe, 1);
    abort_buffer[7] ^= 1;
    vsr_sim_crash(sim, 0);
}

static void connected_pair(struct vsr_sim **sim_out, struct vsr_io_executor *c,
                           struct vsr_io_executor *s, int *client_fd,
                           int *server_fd)
{
    struct vsr_sim_faults faults = slow_faults();
    struct vsr_sim *sim = make_world(seed, 2, &faults);
    int listener;

    *c = vsr_sim_executor(sim, 0);
    *s = vsr_sim_executor(sim, 1);
    listener = listen_on(sim, *s, 1, PORT);
    connect_pair(sim, *c, *s, listener, 1, client_fd, server_fd);
    *sim_out = sim;
}

/* A zero-copy send's bytes change before the NOTIF. */
static void body_zero_copy_changed(void)
{
    struct vsr_sim *sim;
    struct vsr_io_executor c;
    struct vsr_io_executor s;
    int client;
    int server;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;

    connected_pair(&sim, &c, &s, &client, &server);
    sqe = make_sqe(VSR_IO_SQE_SEND, client, 0x92);
    sqe.addr = abort_buffer;
    sqe.length = 64;
    sqe.op_flags = VSR_IO_SEND_ZERO_COPY;
    submit(c, &sqe, 1);
    cqe = wait_one(sim, c);
    CHECK(cqe.result == 64 && cqe.flags == VSR_IO_CQE_MORE);
    advance_to(sim, vsr_sim_now(sim) + 5 * MS); /* Delivered but not ACKed. */
    abort_buffer[1] ^= 1;
    (void)settle(sim);
}

/* A provided buffer changes while the kernel owns it: caught at
 * unregistration. */
static void body_provided_changed(void)
{
    struct vsr_sim_faults faults = slow_faults();
    struct vsr_sim *sim = make_world(seed, 1, &faults);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_io_region memory = {.base = ring_memory,
                                   .size = sizeof(ring_memory)};
    struct vsr_io_buffer buffer = {
        .base = abort_buffer, .length = sizeof(abort_buffer), .id = 1};

    CHECK(ex.ops->buffer_ring(ex.ctx, 3, 8, 0, &memory) == 0);
    CHECK(ex.ops->provide(ex.ctx, 3, &buffer, 1) == 0);
    abort_buffer[100] ^= 1;
    (void)ex.ops->buffer_ring(ex.ctx, 3, 0, 0, NULL);
}

/* The same, caught at a crash. */
static void body_provided_changed_crash(void)
{
    struct vsr_sim_faults faults = slow_faults();
    struct vsr_sim *sim = make_world(seed, 1, &faults);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_io_region memory = {.base = ring_memory,
                                   .size = sizeof(ring_memory)};
    struct vsr_io_buffer buffer = {
        .base = abort_buffer, .length = sizeof(abort_buffer), .id = 1};

    CHECK(ex.ops->buffer_ring(ex.ctx, 3, 8, 0, &memory) == 0);
    CHECK(ex.ops->provide(ex.ctx, 3, &buffer, 1) == 0);
    abort_buffer[100] ^= 1;
    vsr_sim_crash(sim, 0);
}

/* A buffer is provided while a send still reads it. */
static void body_provide_in_flight(void)
{
    struct vsr_sim *sim;
    struct vsr_io_executor c;
    struct vsr_io_executor s;
    int client;
    int server;
    struct vsr_io_sqe sqe;
    struct vsr_io_cqe cqe;
    struct vsr_io_region memory = {.base = ring_memory,
                                   .size = sizeof(ring_memory)};
    struct vsr_io_buffer buffer = {
        .base = abort_buffer + 32, .length = 64, .id = 1};

    connected_pair(&sim, &c, &s, &client, &server);
    sqe = make_sqe(VSR_IO_SQE_SEND, client, 0x93);
    sqe.addr = abort_buffer;
    sqe.length = 64;
    sqe.op_flags = VSR_IO_SEND_ZERO_COPY;
    submit(c, &sqe, 1);
    cqe = wait_one(sim, c);
    CHECK(cqe.result == 64 && cqe.flags == VSR_IO_CQE_MORE);
    CHECK(c.ops->buffer_ring(c.ctx, 3, 8, 0, &memory) == 0);
    (void)c.ops->provide(c.ctx, 3, &buffer, 1);
}

/* A buffer is provided twice. */
static void body_provide_twice(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_io_region memory = {.base = ring_memory,
                                   .size = sizeof(ring_memory)};
    struct vsr_io_buffer buffer = {.base = abort_buffer, .length = 64, .id = 1};

    CHECK(ex.ops->buffer_ring(ex.ctx, 3, 8, 0, &memory) == 0);
    CHECK(ex.ops->provide(ex.ctx, 3, &buffer, 1) == 0);
    (void)ex.ops->provide(ex.ctx, 3, &buffer, 1);
}

/* A handle from before a crash. */
static void body_stale_handle(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);

    vsr_sim_crash(sim, 0);
    (void)ex.ops->now(ex.ctx);
}

/* The same handle after a restart handed out a fresh one. */
static void body_stale_handle_restarted(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_io_sqe sqe = make_sqe(VSR_IO_SQE_NOP, -1, 0x94);

    vsr_sim_crash(sim, 0);
    CHECK(vsr_sim_restart(sim, 0).ops != NULL);
    (void)ex.ops->submit_and_wait(ex.ctx, &sqe, 1, NULL, 0, 0, 0);
}

/* Reacquiring a registrar while the node is down cannot revive it. */
static void body_crashed_registrar(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);

    vsr_sim_crash(sim, 0);
    struct vsr_io_registrar reg = vsr_sim_registrar(sim, 0);

    if (reg.ops != NULL) {
        (void)reg.ops->update_buffer(reg.ctx, 0, NULL);
    }
}

/* A fresh handle after restart must not make an older registrar usable. */
static void body_restarted_registrar(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    struct vsr_io_registrar reg = vsr_sim_registrar(sim, 0);

    vsr_sim_crash(sim, 0);
    (void)vsr_sim_restart(sim, 0);
    if (reg.ops != NULL) {
        (void)reg.ops->buffer_ring(reg.ctx, 3, 0, 0, NULL);
    }
}

static void test_registrar_incarnation(void)
{
    struct vsr_sim *sim = make_world(seed, 1, NULL);
    const struct vsr_io_region ring = {ring_memory, sizeof(ring_memory)};
    const struct vsr_io_region region = {abort_buffer, sizeof(abort_buffer)};
    struct vsr_io_executor ex = vsr_sim_executor(sim, 0);
    struct vsr_io_registrar reg = vsr_sim_registrar(sim, 1);

    CHECK(reg.ops == NULL && reg.ctx == NULL);
    reg = vsr_sim_registrar(sim, 0);
    CHECK(reg.ops != NULL);
    CHECK(ex.ops->register_buffers(ex.ctx, 1) == 0);
    CHECK(reg.ops->update_buffer(reg.ctx, 0, &region) == 0);
    CHECK(reg.ops->buffer_ring(reg.ctx, 3, 8, 0, &ring) == 0);
    CHECK(ex.ops->buffer_ring(ex.ctx, 3, 8, 0, &ring) == -EEXIST);
    vsr_sim_crash(sim, 0);
    ex = vsr_sim_restart(sim, 0);
    CHECK(ex.ops != NULL);
    reg = vsr_sim_registrar(sim, 0);
    CHECK(reg.ops != NULL);
    CHECK(ex.ops->register_buffers(ex.ctx, 1) == 0);
    CHECK(reg.ops->update_buffer(reg.ctx, 0, &region) == 0);
    CHECK(reg.ops->buffer_ring(reg.ctx, 3, 8, 0, &ring) == 0);
    CHECK(reg.ops->buffer_ring(reg.ctx, 3, 0, 0, NULL) == 0);
    CHECK(reg.ops->update_buffer(reg.ctx, 0, NULL) == 0);
    vsr_sim_destroy(sim);
}

static void test_aborts(void)
{
    /* The controls: the same bodies without the offending change run to
     * completion in the other tests; here every body must abort. */
    fill(abort_buffer, sizeof(abort_buffer), 0x33);
    expect_abort(body_write_changed);
    expect_abort(body_write_changed_crash);
    expect_abort(body_zero_copy_changed);
    expect_abort(body_provided_changed);
    expect_abort(body_provided_changed_crash);
    expect_abort(body_provide_in_flight);
    expect_abort(body_provide_twice);
    expect_abort(body_stale_handle);
    expect_abort(body_stale_handle_restarted);
    expect_abort(body_crashed_registrar);
    expect_abort(body_restarted_registrar);
}

/* ------------------------------------------------------------------------
 * Single completion of a rejected zero-copy send, reserved user_data,
 * GETSOCKOPT levels, simulated SO_REUSEADDR, ACCEPT with DIRECT and no slot,
 * O_DIRECT alignment, registration errno values
 * (decisions/zero-copy-completion-count and decisions/executor-conformance-cases)
 * --------------------------------------------------------------------- */

static _Alignas(4096) unsigned char direct_buffer[3 * BLOCK];

static void test_contract_details(void)
{
    struct vsr_sim_faults faults;
    struct vsr_sim *sim;
    struct vsr_io_executor ex0;
    struct vsr_io_executor ex1;
    int listener;
    int client;
    int server;
    int fd;
    int32_t result;
    int option;
    unsigned char bytes[64];
    struct vsr_io_sqe sqes[2];
    struct vsr_io_cqe cqes[2];
    struct vsr_io_cqe cqe;
    struct vsr_io_address address;

    memset(&faults, 0, sizeof(faults));
    faults.network.delay_min_ns = 1 * MS;
    faults.network.delay_max_ns = 1 * MS;
    sim = make_world(seed, 2, &faults);
    ex0 = vsr_sim_executor(sim, 0);
    ex1 = vsr_sim_executor(sim, 1);
    listener = listen_on(sim, ex1, 1, PORT);
    connect_pair(sim, ex0, ex1, listener, 1, &client, &server);

    /* A zero-copy send rejected at validation completes exactly once,
     * MORE clear and without a NOTIF (decisions/zero-copy-completion-count). */
    sqes[0] = make_sqe(VSR_IO_SQE_SEND, client, 0xA0);
    sqes[0].flags = VSR_IO_SQE_SKIP_SUCCESS;
    sqes[0].addr = bytes;
    sqes[0].length = 8;
    sqes[0].op_flags = VSR_IO_SEND_ZERO_COPY;
    submit(ex0, sqes, 1);
    CHECK(reap(ex0, cqes, 2) == 1);
    CHECK(cqes[0].user_data == 0xA0 && cqes[0].result == -EINVAL &&
          cqes[0].flags == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 0);
    (void)settle(sim);
    CHECK(reap(ex0, cqes, 2) == 0);
    sqes[0].flags = 0;
    sqes[0].op_flags = VSR_IO_SEND_ZERO_COPY | 0x80; /* Unknown flag. */
    submit(ex0, sqes, 1);
    CHECK(reap(ex0, cqes, 2) == 1 && cqes[0].result == -EINVAL &&
          cqes[0].flags == 0);
    CHECK(vsr_sim_inflight(sim, 0) == 0);
    /* A zero-copy send that fails later still posts both, result first. */
    sqes[0].op_flags = VSR_IO_SEND_ZERO_COPY;
    sqes[0].fd = listener; /* This socket listens, but is not connected. */
    submit(ex1, sqes, 1);
    (void)settle(sim);
    CHECK(reap(ex1, cqes, 2) == 2);
    CHECK(cqes[0].result == -ENOTCONN && cqes[0].flags == VSR_IO_CQE_MORE);
    CHECK(cqes[1].result == 0 && cqes[1].flags == VSR_IO_CQE_NOTIF);

    /* The AF_UNIX refusal also needs no ACK or virtual time. The shared
     * executor conformance test checks the refusal on a connected socket. */
    sqes[1] = make_sqe(VSR_IO_SQE_SOCKET, -1, 0xA0);
    sqes[1].length = AF_UNIX;
    sqes[1].op_flags = SOCK_STREAM;
    fd = run(sim, ex1, &sqes[1]).result;
    CHECK(fd >= 0);
    send_zero_copy(ex1, fd, "a", 1, -EOPNOTSUPP, 0xA0);
    {
        uint64_t at = vsr_sim_now(sim);

        CHECK(vsr_sim_advance(sim) == 1 && vsr_sim_now(sim) == at);
    }
    check_send_cqe(ex1, 0xA0, 0, VSR_IO_CQE_NOTIF);
    no_cqe(ex1);
    CHECK(close_fd(sim, ex1, fd) == 0);

    /* user_data UINT64_MAX is reserved: the batch is refused whole. */
    sqes[0] = make_sqe(VSR_IO_SQE_NOP, -1, 0xA1);
    sqes[1] = make_sqe(VSR_IO_SQE_NOP, -1, UINT64_MAX);
    CHECK(ex0.ops->submit_and_wait(ex0.ctx, sqes, 2, NULL, 0, 0, 0) == -EINVAL);
    CHECK(reap(ex0, cqes, 2) == 0 && vsr_sim_inflight(sim, 0) == 0);

    /* GETSOCKOPT serves SOL_SOCKET only; SETSOCKOPT takes TCP_NODELAY. */
    option = 1;
    sqes[0] = make_sqe(VSR_IO_SQE_SETSOCKOPT, client, 0xA2);
    sqes[0].op_flags = (IPPROTO_TCP << 16) | TCP_NODELAY;
    sqes[0].addr = &option;
    sqes[0].length = sizeof(option);
    CHECK(run(sim, ex0, &sqes[0]).result == 0);
    sqes[0].op_flags = (SOL_SOCKET << 16) | SO_KEEPALIVE;
    CHECK(run(sim, ex0, &sqes[0]).result == 0);
    option = 0;
    sqes[0].opcode = VSR_IO_SQE_GETSOCKOPT;
    CHECK(run(sim, ex0, &sqes[0]).result == (int32_t)sizeof(option));
    CHECK(option == 1);
    sqes[0].op_flags = (IPPROTO_TCP << 16) | TCP_NODELAY;
    CHECK(run(sim, ex0, &sqes[0]).result == -EOPNOTSUPP);
    sqes[0].op_flags = (SOL_SOCKET << 16) | UINT16_MAX; /* Unknown option. */
    CHECK(run(sim, ex0, &sqes[0]).result == -ENOPROTOOPT);
    sqes[0].opcode = VSR_IO_SQE_SETSOCKOPT;
    CHECK(run(sim, ex0, &sqes[0]).result == -ENOPROTOOPT);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, server) == 0);

    /* SO_REUSEADDR defaults to off and round-trips as a native int. */
    sqes[0].fd = listener;
    sqes[0].op_flags = (SOL_SOCKET << 16) | SO_REUSEADDR;
    sqes[0].opcode = VSR_IO_SQE_GETSOCKOPT;
    option = -1;
    CHECK(run(sim, ex1, &sqes[0]).result == (int32_t)sizeof(option));
    CHECK(option == 0);
    option = 1;
    sqes[0].opcode = VSR_IO_SQE_SETSOCKOPT;
    CHECK(run(sim, ex1, &sqes[0]).result == 0);
    sqes[0].opcode = VSR_IO_SQE_GETSOCKOPT;
    option = -1;
    CHECK(run(sim, ex1, &sqes[0]).result == (int32_t)sizeof(option));
    CHECK(option == 1);

    /* Even with reuse enabled on both sockets, the live listener owns its
     * address (docs/design/sim.md, Network). */
    fd = open_socket(sim, ex1);
    sqes[0].opcode = VSR_IO_SQE_SETSOCKOPT;
    sqes[0].fd = fd;
    CHECK(run(sim, ex1, &sqes[0]).result == 0);
    address = vsr_sim_address(sim, 1, PORT);
    sqes[0] = make_sqe(VSR_IO_SQE_BIND, fd, 0xA2);
    sqes[0].addr = &address.sockaddr;
    sqes[0].length = address.length;
    CHECK(run(sim, ex1, &sqes[0]).result == -EADDRINUSE);
    CHECK(close_fd(sim, ex1, fd) == 0);

    /* Registration errno values. */
    CHECK(ex1.ops->register_files(ex1.ctx, 1) == 0);
    CHECK(ex1.ops->register_files(ex1.ctx, 1) == -EBUSY);
    CHECK(ex1.ops->register_buffers(ex1.ctx, 1) == 0);
    CHECK(ex1.ops->register_buffers(ex1.ctx, 1) == -EBUSY);
    CHECK(ex1.ops->provide(ex1.ctx, 9, NULL, 0) == -ENOENT);
    CHECK(ex1.ops->buffer_ring(ex1.ctx, 9, 0, 0, NULL) == -ENOENT);

    /* ACCEPT with DIRECT and no free slot: the connection is accepted and
     * closed (the peer sees a reset), -ENFILE ends the multishot, and a
     * later connection stays queued until a slot is free. Node 0 has no
     * table at all, which is no free slot either. */
    sqes[0] = make_sqe(VSR_IO_SQE_OPENAT, VSR_SIM_ROOT, 0xA3);
    sqes[0].flags = VSR_IO_SQE_DIRECT;
    sqes[0].fd2 = 0;
    sqes[0].addr = "slot";
    sqes[0].op_flags = O_CREAT | O_RDWR;
    CHECK(run(sim, ex1, &sqes[0]).result == 0); /* Slot 0 is taken. */
    sqes[0].fd2 = VSR_IO_SLOT_ALLOC;
    CHECK(run(sim, ex1, &sqes[0]).result == -ENFILE);
    CHECK(run(sim, ex0, &sqes[0]).result == -ENFILE);
    sqes[0] = make_sqe(VSR_IO_SQE_ACCEPT, listener, 0xA4);
    sqes[0].flags = VSR_IO_SQE_DIRECT;
    sqes[0].fd2 = VSR_IO_SLOT_ALLOC;
    sqes[0].op_flags = VSR_IO_ACCEPT_MULTISHOT;
    submit(ex1, sqes, 1);
    client = connect_to(sim, ex0, 1, PORT, &result);
    CHECK(result == 0);
    cqe = wait_one(sim, ex1);
    CHECK(cqe.user_data == 0xA4 && cqe.result == -ENFILE && cqe.flags == 0);
    CHECK(vsr_sim_inflight(sim, 1) == 0);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == -ECONNRESET);
    CHECK(close_fd(sim, ex0, client) == 0);
    client = connect_to(sim, ex0, 1, PORT, &result);
    CHECK(result == 0); /* Queued: nobody accepts yet. */
    sqes[1] = make_sqe(VSR_IO_SQE_CLOSE, 0, 0xA5);
    sqes[1].flags = VSR_IO_SQE_FIXED_FILE;
    CHECK(run(sim, ex1, &sqes[1]).result == 0); /* Slot 0 is free. */
    submit(ex1, sqes, 1);
    cqe = wait_one(sim, ex1);
    CHECK(cqe.user_data == 0xA4 && cqe.result == 0 &&
          cqe.flags == VSR_IO_CQE_MORE);
    CHECK(send_bytes(sim, ex0, client, "slot", 4) == 4);
    sqes[1] = make_sqe(VSR_IO_SQE_RECV, 0, 0xA6);
    sqes[1].flags = VSR_IO_SQE_FIXED_FILE;
    sqes[1].addr = bytes;
    sqes[1].length = sizeof(bytes);
    CHECK(run(sim, ex1, &sqes[1]).result == 4 && memcmp(bytes, "slot", 4) == 0);
    sqes[1] = make_sqe(VSR_IO_SQE_CANCEL, -1, 0xA7);
    sqes[1].offset = 0xA4;
    submit(ex1, &sqes[1], 1);
    CHECK(reap(ex1, cqes, 2) == 2 && cqes[0].result == -ECANCELED);
    sqes[1] = make_sqe(VSR_IO_SQE_CLOSE, 0, 0xA8);
    sqes[1].flags = VSR_IO_SQE_FIXED_FILE;
    CHECK(run(sim, ex1, &sqes[1]).result == 0);
    CHECK(recv_bytes(sim, ex0, client, bytes, sizeof(bytes)) == 0);
    CHECK(close_fd(sim, ex0, client) == 0);
    CHECK(close_fd(sim, ex1, listener) == 0);

    /* O_DIRECT: offset and length must be block multiples; a misaligned
     * address is served. */
    fd = open_at(sim, ex0, VSR_SIM_ROOT, "direct", O_CREAT | O_RDWR | O_DIRECT);
    CHECK(fd >= 0);
    fill(direct_buffer, sizeof(direct_buffer), 0x77);
    CHECK(write_at(sim, ex0, fd, 0, direct_buffer + 1, (uint32_t)BLOCK) ==
          (int32_t)BLOCK);
    CHECK(write_at(sim, ex0, fd, BLOCK, direct_buffer, (uint32_t)BLOCK - 1) ==
          -EINVAL);
    CHECK(write_at(sim, ex0, fd, 1, direct_buffer, (uint32_t)BLOCK) == -EINVAL);
    CHECK(read_at(sim, ex0, fd, 0, direct_buffer + 3, (uint32_t)BLOCK) ==
          (int32_t)BLOCK);
    CHECK(read_at(sim, ex0, fd, 0, direct_buffer, 100) == -EINVAL);
    CHECK(read_at(sim, ex0, fd, 8, direct_buffer, (uint32_t)BLOCK) == -EINVAL);
    CHECK(close_fd(sim, ex0, fd) == 0);
    (void)settle(sim);
    vsr_sim_destroy(sim);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        seed = strtoull(argv[1], NULL, 0);
    }
    printf("sim_world seed %" PRIu64 "\n", seed);
    test_errors();
    test_clock();
    test_advance();
    test_partitions();
    test_socket_options();
    test_partition_retries();
    test_default_partition_ceiling();
    test_cancelled_partition_retries();
    test_partition_retry_saturation();
    test_partition_retry_ack();
    test_partition_and_random_faults();
    test_engine_partition_ceiling();
    test_delayed_ack();
    test_piggyback_ack();
    test_loopback_ack();
    test_discarded_sends();
    test_close_holds();
    test_crash_model();
    test_crash_names();
    test_crash_names_fsync();
    test_crash_names_space();
    test_crash_names_rules();
    test_crash_names_replay();
    test_node_disk();
    test_error_ops();
    test_disk_hang();
    test_disk_hang_ops();
    test_failed_fsync();
    test_disk_draws();
    test_directories();
    test_listing();
    test_contract_details();
    test_reproducibility();
    test_registrar_incarnation();
    test_aborts();
    return 0;
}
