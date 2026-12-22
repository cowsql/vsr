#ifndef KV_CONNECTIONS_H
#define KV_CONNECTIONS_H

#include "kv-wire.h"
#include "vsr-io.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The server's client connections. The library has no client surface, so the
 * listener and the sockets are the server's own. The loop publishes their
 * records alongside the engine's on its ring, under a separate owner tag.
 *
 * A connection has one request at a time and goes around this circle, with at
 * most one record in flight:
 *
 *   SENDING     the hello first, then each reply
 *   RECEIVING   until a whole request is here
 *   READY       until the server submits it to its replica
 *   WAITING     until the core answers its route
 *
 * A RETIRING place has no record in flight but still owns its fd. It is not
 * free until the outer loop disposes of the fd.
 *
 * The core keeps a route until it answers it, whatever becomes of the client.
 * So a place that waits isn't free for another connection, even if its client
 * left, and the core never knows of more routes than there are places. Nothing
 * watches the socket of a waiting connection: a client that left shows when the
 * reply is sent.
 */

#define KV_CONNECTIONS 16u

enum kv_phase {
    KV_FREE,
    KV_SENDING,
    KV_RECEIVING,
    KV_READY,
    KV_WAITING,
    KV_RETIRING
};

struct kv_connection {
    enum kv_phase phase;
    int fd;
    bool in_flight; /* A record of this connection has yet to complete. */
    uint64_t route; /* WAITING only */
    size_t received;
    size_t sent;
    size_t to_send;
    uint8_t in[KV_REQUEST_FRAME]; /* Holds the request until the next one. */
    uint8_t out[KV_REPLY_FRAME];
};

struct kv_connections {
    int listener;
    uint64_t node;
    uint8_t owner;        /* The tag of the records' user_data. */
    bool accepting;       /* An ACCEPT is in flight. */
    bool closing;         /* Only what is being sent still goes out. */
    uint64_t accept_at;   /* Not before this time, after a failed ACCEPT. */
    int32_t accept_error; /* Positive errno to log, or zero. */
    struct kv_connection places[KV_CONNECTIONS];
};

/* Opens a TCP listener that can be rebound after a restart. Returns the
 * descriptor or a negative errno. */
int kv_listen_tcp(const struct sockaddr_in *address);

/* Listens at the client's address. Returns 0 or a negative errno. */
int kv_connections_open(struct kv_connections *c, uint8_t owner, uint64_t node,
                        const struct sockaddr_in *address);
/* Takes the completion of one of its records. */
void kv_connections_complete(struct kv_connections *c,
                             const struct vsr_io_cqe *cqe, uint64_t now_ns);
/* Appends the records it wants in flight, at most capacity, and returns when it
 * has to be asked again at the latest. */
uint64_t kv_connections_prepare(struct kv_connections *c, uint64_t now_ns,
                                struct vsr_io_sqe *sqes, uint32_t capacity,
                                uint32_t *count);

/* A connection with a request to submit, or NULL. */
struct kv_connection *kv_connections_ready(struct kv_connections *c,
                                           struct kv_request *request);
/* Its request was submitted under this route. */
void kv_connections_submitted(struct kv_connections *c,
                              struct kv_connection *connection, uint64_t route);
/* The core answered a route. Copies the reply. */
void kv_connections_reply(struct kv_connections *c, uint64_t route,
                          const struct vsr_reply *reply);

/* Disposes of retired descriptors and logs accept errors. Call outside the
 * iteration, before waiting for completions (also during shutdown). */
void kv_connections_flush(struct kv_connections *c);

/* Closes every socket. The ring must be gone, and its records with it. */
void kv_connections_close(struct kv_connections *c);

#endif /* KV_CONNECTIONS_H */
