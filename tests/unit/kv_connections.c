/* Ring-free check of kv's descriptor ownership, accept backoff and diagnostics
 * when client processing is split from the outer loop's effects. */
#include "config.h"

#include "kv-connections.h"
#include "kv.h"
#include "lib/check.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#define NOW UINT64_C(200000000)
#define OWNER 7u

static unsigned logs;
static char last_log[128];

void kv_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    (void)vsnprintf(last_log, sizeof(last_log), format, args);
    va_end(args);
    logs++;
}

/* The pipe stands in for the listener; dup gives each successful ACCEPT a
 * real descriptor, with no kernel ring needed to deliver the records. */
static void open_fixture(struct kv_connections *c, int pipe_fds[2])
{
    CHECK(pipe(pipe_fds) == 0);
    memset(c, 0, sizeof(*c));
    c->listener = pipe_fds[0];
    c->owner = OWNER;
}

static uint32_t prepare(struct kv_connections *c, struct vsr_io_sqe sqes[2])
{
    uint32_t count = 0;

    (void)kv_connections_prepare(c, NOW, sqes, 2, &count);
    return count;
}

static void complete(struct kv_connections *c, const struct vsr_io_sqe *sqe,
                     int32_t result)
{
    const struct vsr_io_cqe cqe = {.user_data = sqe->user_data,
                                   .result = result};

    kv_connections_complete(c, &cqe, NOW);
}

static void closed(int fd)
{
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

enum termination { EOF_RECEIVE, BROKEN_FRAME, REFUSED_REQUEST };

static void retire(enum termination end)
{
    struct kv_connections c;
    struct vsr_io_sqe sqes[2], hello[KV_CONNECTIONS];
    struct kv_request request = {0};
    uint8_t *input = NULL;
    uint64_t deadline;
    uint32_t count = 0;
    int pipe_fds[2];
    int clients[KV_CONNECTIONS];

    open_fixture(&c, pipe_fds);
    CHECK(prepare(&c, sqes) == 1);
    CHECK(sqes[0].opcode == VSR_IO_SQE_ACCEPT);
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        clients[i] = dup(pipe_fds[1]);
        CHECK(clients[i] >= 0);
        complete(&c, &sqes[i == 0 ? 0 : 1], clients[i]);
        CHECK(prepare(&c, sqes) == (i + 1 == KV_CONNECTIONS ? 1u : 2u));
        CHECK(sqes[0].opcode == VSR_IO_SQE_SEND);
        CHECK(sqes[0].fd == clients[i]);
        hello[i] = sqes[0];
        if (i + 1 < KV_CONNECTIONS) {
            CHECK(sqes[1].opcode == VSR_IO_SQE_ACCEPT);
        }
    }

    complete(&c, &hello[0], (int32_t)hello[0].length);
    CHECK(prepare(&c, sqes) == 1);
    CHECK(sqes[0].opcode == VSR_IO_SQE_RECV);
    CHECK(sqes[0].fd == clients[0]);
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        if (sqes[0].addr == c.places[i].in) {
            input = c.places[i].in;
            break;
        }
    }
    CHECK(input != NULL);
    switch (end) {
    case EOF_RECEIVE:
        complete(&c, &sqes[0], 0);
        break;
    case BROKEN_FRAME:
        memset(input, 0, KV_LENGTH_BYTES); /* Length is too short. */
        complete(&c, &sqes[0], KV_LENGTH_BYTES);
        break;
    case REFUSED_REQUEST:
        /* A complete frame, but with a client ID and number of zero. */
        complete(&c, &sqes[0], (int32_t)kv_write_request(input, &request));
        CHECK(kv_connections_ready(&c, &request) == NULL);
        break;
    }
    CHECK(fcntl(clients[0], F_GETFD) >= 0);
    /* The place is still occupied, but flush will make it available. A
     * prepare-before-flush caller must get another turn without an I/O CQE. */
    deadline = kv_connections_prepare(&c, NOW, sqes, 2, &count);
    CHECK(count == 0);
    CHECK(deadline == NOW);
    CHECK(fcntl(clients[0], F_GETFD) >= 0);
    kv_connections_flush(&c);
    closed(clients[0]);

    /* Another client can progress, and the place can now accept a new one. */
    complete(&c, &hello[1], (int32_t)hello[1].length);
    CHECK(prepare(&c, sqes) == 2);
    CHECK(sqes[0].opcode == VSR_IO_SQE_RECV);
    CHECK(sqes[0].fd == clients[1]);
    CHECK(fcntl(clients[1], F_GETFD) >= 0);
    CHECK(sqes[1].opcode == VSR_IO_SQE_ACCEPT);

    /* If flush or teardown repeats the old close, it closes this unrelated
     * descriptor instead. As with other fake records, no ring owns buffers. */
    CHECK(dup2(pipe_fds[1], clients[0]) == clients[0]);
    kv_connections_flush(&c);
    CHECK(fcntl(clients[0], F_GETFD) >= 0);
    kv_connections_close(&c);
    CHECK(close(clients[0]) == 0);
    CHECK(close(pipe_fds[1]) == 0);
}

static void retry_accept(void)
{
    struct kv_connections c;
    struct vsr_io_sqe sqes[2];
    int pipe_fds[2];
    uint32_t count = 0;
    const uint64_t retry_at = NOW + UINT64_C(100000000);
    char expected[sizeof(last_log)];

    open_fixture(&c, pipe_fds);
    CHECK(prepare(&c, sqes) == 1);
    CHECK(sqes[0].opcode == VSR_IO_SQE_ACCEPT);
    complete(&c, &sqes[0], -EMFILE);
    CHECK(logs == 0);
    CHECK(kv_connections_prepare(&c, NOW, sqes, 2, &count) == retry_at);
    CHECK(count == 0 && logs == 0);
    kv_connections_flush(&c);
    CHECK(logs == 1);
    (void)snprintf(expected, sizeof(expected), "can't accept a client: %s",
                   strerror(EMFILE));
    CHECK(strcmp(last_log, expected) == 0);
    kv_connections_flush(&c);
    CHECK(logs == 1);
    CHECK(kv_connections_prepare(&c, retry_at - 1, sqes, 2, &count) ==
          retry_at);
    CHECK(count == 0);
    (void)kv_connections_prepare(&c, retry_at, sqes, 2, &count);
    CHECK(count == 1 && sqes[0].opcode == VSR_IO_SQE_ACCEPT);
    kv_connections_close(&c);
    CHECK(close(pipe_fds[1]) == 0);
}

static void late_accept(void)
{
    struct kv_connections c;
    struct vsr_io_sqe sqes[2];
    int pipe_fds[2], client;

    open_fixture(&c, pipe_fds);
    CHECK(prepare(&c, sqes) == 1);
    CHECK(sqes[0].opcode == VSR_IO_SQE_ACCEPT);
    c.closing = true;
    client = dup(pipe_fds[1]);
    CHECK(client >= 0);
    complete(&c, &sqes[0], client); /* ACCEPT won the race with cancellation. */
    CHECK(fcntl(client, F_GETFD) >= 0);
    kv_connections_flush(&c);
    kv_connections_close(&c);
    closed(client);
    CHECK(close(pipe_fds[1]) == 0);
}

static void cancelled_accept(void)
{
    struct kv_connections c;
    struct vsr_io_sqe sqes[2];
    int pipe_fds[2];
    unsigned before = logs;

    open_fixture(&c, pipe_fds);
    CHECK(prepare(&c, sqes) == 1 && sqes[0].opcode == VSR_IO_SQE_ACCEPT);
    c.closing = true;
    complete(&c, &sqes[0], -ECANCELED);
    CHECK(!c.accepting);
    kv_connections_close(&c);
    CHECK(logs == before); /* Expected shutdown, not an accept failure. */
    CHECK(close(pipe_fds[1]) == 0);
}

int main(void)
{
    retire(EOF_RECEIVE);
    retire(BROKEN_FRAME);
    retire(REFUSED_REQUEST);
    retry_accept();
    late_accept();
    cancelled_accept();
    return 0;
}
