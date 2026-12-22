#include "config.h"

#include "kv-connections.h"

#include "kv.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* user_data: a place's index, or this. */
#define ACCEPT_RECORD KV_CONNECTIONS

#define ACCEPT_RETRY_NS UINT64_C(100000000)

static int listen_clients(const struct sockaddr_in *address)
{
    int on = 1;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        return -errno;
    }
    /* Set this before bind on every start, so an accepted connection in
     * TIME_WAIT won't hold the port across a restart. */
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0 ||
        bind(fd, (const struct sockaddr *)(const void *)address,
             sizeof(*address)) != 0 ||
        listen(fd, SOMAXCONN) != 0) {
        int error = errno;

        (void)close(fd);
        return -error;
    }
    return fd;
}

int kv_connections_open(struct kv_connections *c, uint8_t owner, uint64_t node,
                        const struct sockaddr_in *address)
{
    memset(c, 0, sizeof(*c));
    c->owner = owner;
    c->node = node;
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        c->places[i].fd = -1;
    }
    c->listener = listen_clients(address);
    return c->listener < 0 ? c->listener : 0;
}

/* No record is in flight, but the place still owns its fd until flush. */
static void retire(struct kv_connection *connection)
{
    connection->phase = KV_RETIRING;
}

static void receive_next(struct kv_connection *connection)
{
    connection->phase = KV_RECEIVING;
    connection->route = 0;
    connection->received = 0;
}

static void send_frame(struct kv_connection *connection, size_t size)
{
    connection->phase = KV_SENDING;
    connection->route = 0;
    connection->sent = 0;
    connection->to_send = size;
}

static void accepted(struct kv_connections *c, int32_t result, uint64_t now_ns)
{
    c->accepting = false;
    if (result < 0) {
        if (c->closing && result == -ECANCELED) {
            return;
        }
        c->accept_error = -result;
        c->accept_at = now_ns + ACCEPT_RETRY_NS;
        return;
    }
    /* An ACCEPT goes out only while a place is free, one at a time.
     * Even during shutdown, keep a successful result for teardown. */
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        struct kv_connection *connection = &c->places[i];

        if (connection->phase == KV_FREE) {
            connection->fd = result;
            send_frame(connection, kv_write_hello(connection->out, c->node));
            return;
        }
    }
}

void kv_connections_complete(struct kv_connections *c,
                             const struct vsr_io_cqe *cqe, uint64_t now_ns)
{
    uint32_t record = (uint32_t)(cqe->user_data & UINT32_MAX);
    struct kv_connection *connection;
    struct kv_request request;

    if (record == ACCEPT_RECORD) {
        accepted(c, cqe->result, now_ns);
        return;
    }
    connection = &c->places[record];
    connection->in_flight = false;
    if (cqe->result <= 0) {
        retire(connection); /* The client's end, or an error. */
        return;
    }
    if (connection->phase == KV_SENDING) {
        connection->sent += (size_t)cqe->result;
        if (connection->sent == connection->to_send) {
            receive_next(connection);
        }
        return;
    }
    connection->received += (size_t)cqe->result;
    switch (kv_read_request(connection->in, connection->received, &request)) {
    case KV_FRAME_WHOLE:
        connection->phase = KV_READY;
        break;
    case KV_FRAME_BROKEN:
        retire(connection);
        break;
    case KV_FRAME_PARTIAL:
    default:
        break;
    }
}

uint64_t kv_connections_prepare(struct kv_connections *c, uint64_t now_ns,
                                struct vsr_io_sqe *sqes, uint32_t capacity,
                                uint32_t *count)
{
    uint64_t deadline = VSR_NO_DEADLINE;
    bool place = false;
    bool retiring = false;

    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        struct kv_connection *connection = &c->places[i];
        struct vsr_io_sqe *sqe;
        bool sending = connection->phase == KV_SENDING;

        place = place || connection->phase == KV_FREE;
        retiring = retiring || connection->phase == KV_RETIRING;
        if (connection->in_flight ||
            !(sending || (connection->phase == KV_RECEIVING && !c->closing))) {
            continue;
        }
        if (*count == capacity) {
            return now_ns; /* The next iteration has room again. */
        }
        sqe = &sqes[*count];
        memset(sqe, 0, sizeof(*sqe));
        sqe->fd = connection->fd;
        sqe->user_data = VSR_IO_USER_DATA(c->owner, i);
        if (sending) {
            sqe->opcode = VSR_IO_SQE_SEND;
            sqe->addr = connection->out + connection->sent;
            sqe->length = (uint32_t)(connection->to_send - connection->sent);
        } else {
            sqe->opcode = VSR_IO_SQE_RECV;
            sqe->addr = connection->in + connection->received;
            sqe->length =
                (uint32_t)(sizeof(connection->in) - connection->received);
        }
        connection->in_flight = true;
        (*count)++;
    }
    /* Without a place, further clients wait in the listener's backlog. */
    if ((place || retiring) && !c->accepting && !c->closing) {
        if (now_ns < c->accept_at) {
            deadline = c->accept_at;
        } else if (!place || *count == capacity) {
            deadline = now_ns; /* Flush or submission will make room. */
        } else {
            struct vsr_io_sqe *sqe = &sqes[(*count)++];

            memset(sqe, 0, sizeof(*sqe));
            sqe->opcode = VSR_IO_SQE_ACCEPT;
            sqe->fd = c->listener;
            sqe->user_data = VSR_IO_USER_DATA(c->owner, ACCEPT_RECORD);
            c->accepting = true;
        }
    }
    return deadline;
}

/* The connection whose request of the same client and number the core has yet to
 * answer, or NULL. */
static struct kv_connection *find_waiting(struct kv_connections *c,
                                          const struct kv_request *request,
                                          struct kv_request *waiting)
{
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        struct kv_connection *connection = &c->places[i];

        if (connection->phase == KV_WAITING &&
            kv_read_request(connection->in, connection->received, waiting) ==
                KV_FRAME_WHOLE &&
            waiting->id.client.hi == request->id.client.hi &&
            waiting->id.client.lo == request->id.client.lo &&
            waiting->id.number == request->id.number) {
            return connection;
        }
    }
    return NULL;
}

/* Whether the core can take the request and answer it. No client of ours sends
 * one that fails this. The engine or the core would drop an ID or an epoch out
 * of range without a REPLY. And of two requests with one ID and other bytes, the
 * core refuses the second and keeps the route of the first, where a retry would
 * have taken it over (kv_connections_submitted). */
static bool acceptable(struct kv_connections *c,
                       const struct kv_request *request)
{
    struct kv_request waiting;

    return (request->id.client.hi != 0 || request->id.client.lo != 0) &&
           request->id.number != 0 && request->id.number != UINT64_MAX &&
           request->epoch != UINT64_MAX &&
           (find_waiting(c, request, &waiting) == NULL ||
            (waiting.command_size == request->command_size &&
             memcmp(waiting.command, request->command, request->command_size) ==
                 0));
}

struct kv_connection *kv_connections_ready(struct kv_connections *c,
                                           struct kv_request *request)
{
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        struct kv_connection *connection = &c->places[i];

        if (connection->phase != KV_READY) {
            continue;
        }
        (void)kv_read_request(connection->in, connection->received, request);
        if (acceptable(c, request)) {
            return connection;
        }
        retire(connection);
    }
    return NULL;
}

void kv_connections_submitted(struct kv_connections *c,
                              struct kv_connection *connection, uint64_t route)
{
    struct kv_request request;
    struct kv_request waiting;
    struct kv_connection *older;

    (void)kv_read_request(connection->in, connection->received, &request);
    older = find_waiting(c, &request, &waiting);
    if (older != NULL) {
        /* A retry: the core moves its reply to the new route and forgets the
         * older one, which would hold its place for good. */
        receive_next(older);
    }
    connection->phase = KV_WAITING;
    connection->route = route;
}

void kv_connections_reply(struct kv_connections *c, uint64_t route,
                          const struct vsr_reply *reply)
{
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        struct kv_connection *connection = &c->places[i];

        if (connection->phase == KV_WAITING && connection->route == route) {
            send_frame(connection, kv_write_reply(connection->out, reply));
            return;
        }
    }
    /* Emitted before the core saw the retry that took the route's place here.
     * The retry gets a reply of its own. */
}

static void flush(struct kv_connections *c, bool teardown)
{
    for (uint32_t i = 0; i < KV_CONNECTIONS; ++i) {
        struct kv_connection *connection = &c->places[i];

        if (connection->phase != KV_FREE &&
            (teardown || connection->phase == KV_RETIRING)) {
            (void)close(connection->fd);
            connection->fd = -1;
            connection->phase = KV_FREE;
        }
    }
    if (c->accept_error != 0) {
        kv_log("can't accept a client: %s", strerror(c->accept_error));
        c->accept_error = 0;
    }
}

void kv_connections_flush(struct kv_connections *c)
{
    flush(c, false);
}

void kv_connections_close(struct kv_connections *c)
{
    flush(c, true);
    if (c->listener >= 0) {
        (void)close(c->listener);
        c->listener = -1;
    }
}
