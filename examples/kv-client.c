#define _GNU_SOURCE
#include "config.h"

#include "kv.h"

#include "kv-app.h"
#include "kv-wire.h"
#include "vsr-client.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/*
 * A client: one transaction for each line of stdin, one answer for each on
 * stdout. vsr-client.h decides whom to ask, when to try again and when an answer
 * is final. This file connects, sends, receives and tells it the time.
 * A group restart is a warning on stderr, not a transaction answer.
 *
 * A process is one client of the group: it draws an incarnation once and
 * numbers its transactions, so that the servers execute each of them once,
 * however often it is sent.
 */

#define MILLISECOND UINT64_C(1000000)

/* After so long without an answer, what became of the transaction is unknown. */
#define ANSWER_NS (5000 * MILLISECOND)
/* One attempt, with the search for its server. */
#define ATTEMPT_NS (1000 * MILLISECOND)
#define BACKOFF_NS (10 * MILLISECOND)
#define BACKOFF_MAX_NS (200 * MILLISECOND)

struct server {
    struct sockaddr_in address;
    uint64_t node; /* As its hello said, or 0. */
};

struct client {
    struct server servers[KV_NODES];
    uint32_t next; /* Where the search for a server begins. */

    /* The one connection, to the server `node`. */
    int fd; /* -1: none */
    uint64_t node;
    bool unanswered; /* A request went out, and no reply came. */
    size_t received;
    uint8_t in[KV_REPLY_FRAME];

    struct vsr_client *logic;
    uint32_t lane;
};

static uint64_t now(void)
{
    struct timespec time;

    (void)clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000 * MILLISECOND + (uint64_t)time.tv_nsec;
}

/* -------------------------------------------------------------------------
 * The connection
 * ---------------------------------------------------------------------- */

static void hang_up(struct client *c)
{
    if (c->fd >= 0) {
        (void)close(c->fd);
    }
    c->fd = -1;
    c->unanswered = false;
    c->received = 0;
}

/* Waits until the socket is ready, or without one just waits. Returns false at
 * the deadline. */
static bool wait_for(const struct client *c, short events, uint64_t deadline)
{
    struct pollfd fd = {c->fd, events, 0};

    for (;;) {
        uint64_t time = now();
        struct timespec left;
        int rc;

        if (time >= deadline) {
            return false;
        }
        left.tv_sec = (time_t)((deadline - time) / (1000 * MILLISECOND));
        left.tv_nsec = (long)((deadline - time) % (1000 * MILLISECOND));
        rc = ppoll(&fd, 1, &left, NULL); /* It skips a negative fd. */
        if (rc > 0) {
            return true;
        }
    }
}

/* Receives what is there, once something is. Returns false at the deadline. A
 * connection that ended is hung up. */
static bool receive(struct client *c, uint64_t deadline)
{
    ssize_t size;

    if (!wait_for(c, POLLIN, deadline)) {
        return false;
    }
    size = recv(c->fd, c->in + c->received, sizeof(c->in) - c->received, 0);
    if (size > 0) {
        c->received += (size_t)size;
    } else if (size == 0 || (errno != EAGAIN && errno != EINTR)) {
        hang_up(c);
    }
    return true;
}

static bool dial(struct client *c, struct server *server, uint64_t deadline)
{
    int error = 0;
    socklen_t size = sizeof(error);
    enum kv_frame frame = KV_FRAME_PARTIAL;

    hang_up(c);
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (c->fd < 0) {
        return false;
    }
    if (connect(c->fd, (const struct sockaddr *)(const void *)&server->address,
                sizeof(server->address)) != 0 &&
        (errno != EINPROGRESS || !wait_for(c, POLLOUT, deadline) ||
         getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 ||
         error != 0)) {
        hang_up(c);
        return false;
    }
    while (c->fd >= 0 && frame == KV_FRAME_PARTIAL) {
        if (!receive(c, deadline)) {
            break;
        }
        frame = kv_read_hello(c->in, c->received, &c->node);
    }
    if (c->fd < 0 || frame != KV_FRAME_WHOLE) {
        hang_up(c);
        return false;
    }
    server->node = c->node;
    c->received = 0;
    return true;
}

/* Connects to a node, or to any for VSR_NO_REPLICA. The addresses come in no
 * order, so it tries those whose node it doesn't know yet. */
static bool dial_node(struct client *c, uint64_t node, uint64_t deadline)
{
    uint32_t first = c->next;

    for (uint32_t i = 0; i < KV_NODES; ++i) {
        uint32_t index = (first + i) % KV_NODES;
        struct server *server = &c->servers[index];

        if (node != VSR_NO_REPLICA && server->node != 0 &&
            server->node != node) {
            continue;
        }
        /* The next search begins elsewhere, if this address takes all the
         * time. */
        c->next = (index + 1) % KV_NODES;
        if (dial(c, server, deadline) &&
            (node == VSR_NO_REPLICA || c->node == node)) {
            return true;
        }
    }
    hang_up(c);
    return false;
}

/* -------------------------------------------------------------------------
 * One transaction
 * ---------------------------------------------------------------------- */

/* Sends an attempt. If that fails, the attempt stays without an answer: its
 * deadline brings the next one. */
static void send_attempt(struct client *c,
                         const struct vsr_client_attempt *attempt,
                         uint64_t deadline)
{
    const struct vsr_blob *body = attempt->request.body;
    struct kv_request request = {attempt->request.id, attempt->request.epoch,
                                 body->count > 0 ? body->spans[0].data : NULL,
                                 (size_t)body->size};
    uint8_t frame[KV_REQUEST_FRAME];
    size_t size = kv_write_request(frame, &request);
    size_t sent = 0;

    if (attempt->deadline_ns < deadline) {
        deadline = attempt->deadline_ns;
    }
    /* Never two requests on one connection: the server takes the second only
     * once it has answered the first. */
    if (c->fd < 0 || c->unanswered || c->node != attempt->replica) {
        if (!dial_node(c, attempt->replica, deadline)) {
            return;
        }
    }
    while (sent < size) {
        ssize_t rc = send(c->fd, frame + sent, size - sent, MSG_NOSIGNAL);

        if (rc > 0) {
            sent += (size_t)rc;
        } else if ((errno != EAGAIN && errno != EINTR) ||
                   !wait_for(c, POLLOUT, deadline)) {
            hang_up(c);
            return;
        }
    }
    c->unanswered = true;
}

/* Waits for a reply, at most until the deadline. Returns whether one came. The
 * result lies in c->in. */
static bool receive_reply(struct client *c, struct vsr_reply *reply,
                          struct vsr_span *span, uint64_t deadline)
{
    uint64_t epoch; /* Always 0, for a group that never changes. */

    while (receive(c, deadline)) {
        enum kv_frame frame =
            kv_read_reply(c->in, c->received, reply, span, &epoch);

        if (frame == KV_FRAME_WHOLE) {
            c->unanswered = false;
            c->received = 0;
            return true;
        }
        if (frame == KV_FRAME_BROKEN) {
            hang_up(c);
        }
    }
    return false;
}

/* At first nothing says who the primary is. Whichever server answers is as good
 * a guess as any: if it isn't the primary, it names it. */
static void guess_primary(struct client *c, uint64_t deadline)
{
    struct vsr_client_status status;

    vsr_client_get_status(c->logic, &status);
    if (status.primary == VSR_NO_REPLICA && c->fd < 0 &&
        dial_node(c, VSR_NO_REPLICA, deadline)) {
        (void)vsr_client_learn(c->logic, NULL, c->node);
    }
}

/* Returns the answer's line without the result, which is in the reply after a
 * KV_EXECUTED. *final: the process can't go on after it. */
static const char *transact(struct client *c, const struct vsr_blob *command,
                            struct vsr_reply *reply, struct vsr_span *span,
                            bool *final)
{
    uint64_t start = now();
    uint64_t deadline = start + ANSWER_NS;
    struct vsr_client_outcome outcome;

    *final = true;
    guess_primary(c, start + ATTEMPT_NS);
    memset(&outcome, 0, sizeof(outcome));
    if (vsr_client_begin(c->logic, c->lane, VSR_REQUEST_COMMAND, command, now(),
                         &outcome.attempt) != VSR_OK) {
        return "info client"; /* Not before 2^64 transactions. */
    }
    outcome.action = VSR_CLIENT_RETRY;
    for (;;) {
        uint64_t wake;

        if (outcome.action == VSR_CLIENT_RETRY) {
            send_attempt(c, &outcome.attempt, deadline);
        }
        /* The end of the attempt, or of the pause before the next. */
        wake = vsr_client_deadline(c->logic);
        memset(&outcome, 0, sizeof(outcome));
        if (receive_reply(c, reply, span, wake < deadline ? wake : deadline)) {
            /* What isn't an answer to this request changes nothing. */
            (void)vsr_client_reply(c->logic, c->lane, reply, now(), &outcome);
            if (outcome.restart != 0) {
                fprintf(stderr,
                        "kv: group restarted (number %" PRIu32
                        "); earlier writes may be lost\n",
                        outcome.restart);
            }
        } else if (now() >= deadline) {
            return "info timeout";
        } else {
            (void)vsr_client_time(c->logic, now(), &outcome);
        }
        if (outcome.action == VSR_CLIENT_DONE) {
            *final = false;
            switch (reply->result.code) {
            case KV_EXECUTED:
                return "ok";
            case KV_LIMIT:
                return "fail limit";
            case KV_SYNTAX:
            default:
                return "fail syntax";
            }
        }
        if (outcome.action == VSR_CLIENT_FAILED) {
            switch (outcome.status) {
            case VSR_REPLY_INVALID:
                *final = false;
                return "fail invalid";
            case VSR_REPLY_LIMIT:
                return "info clients";
            case VSR_REPLY_STALE_REQUEST:
            default:
                return "info stale";
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * The process
 * ---------------------------------------------------------------------- */

static bool print_answer(const char *answer, const struct vsr_blob *result)
{
    (void)fputs(answer, stdout);
    for (uint32_t i = 0; i < result->count; ++i) {
        (void)putchar(' ');
        (void)fwrite(result->spans[i].data, 1, result->spans[i].size, stdout);
    }
    (void)putchar('\n');
    return fflush(stdout) == 0;
}

static int answer_lines(struct client *c)
{
    char *line = NULL;
    size_t room = 0;
    ssize_t length;
    int status = KV_DONE;

    while (status == KV_DONE && (length = getline(&line, &room, stdin)) >= 0) {
        size_t size = (size_t)length;
        struct vsr_span bytes = {line, size};
        struct vsr_blob command = {&bytes, size, 1, 0};
        struct vsr_span span;
        struct vsr_reply reply;
        const char *answer;
        bool final = false;

        if (size > 0 && line[size - 1] == '\n') {
            command.size = bytes.size = --size;
        }
        if (size == 0) {
            memset(&command, 0, sizeof(command)); /* An empty blob. */
        }
        memset(&reply, 0, sizeof(reply));
        if (size > KV_COMMAND_BYTES) {
            answer = "fail syntax"; /* A server wouldn't take it. */
        } else {
            answer = transact(c, &command, &reply, &span, &final);
        }
        if (strcmp(answer, "ok") != 0) {
            memset(&reply, 0, sizeof(reply));
        }
        if (!print_answer(answer, &reply.result.data) || final) {
            status = KV_FAILED;
        }
    }
    if (ferror(stdin) != 0) {
        status = KV_FAILED;
    }
    free(line);
    return status;
}

/* Returns the client's memory, or NULL. */
static void *open_lane(struct client *c)
{
    struct vsr_member members[KV_NODES];
    struct vsr_membership seed = {0, members, KV_NODES, (KV_NODES - 1) / 2};
    struct vsr_client_options options;
    struct vsr_layout layout;
    struct vsr_id incarnation;
    void *memory;

    memset(members, 0, sizeof(members));
    for (uint32_t i = 0; i < KV_NODES; ++i) {
        members[i].id = i + 1;
        members[i].role = VSR_MEMBER_FULL;
    }
    memset(&options, 0, sizeof(options));
    options.seed = &seed;
    options.lanes = 1;
    options.members = KV_NODES;
    options.request_timeout_ns = ATTEMPT_NS;
    options.backoff_ns = BACKOFF_NS;
    options.backoff_max_ns = BACKOFF_MAX_NS;
    if (vsr_client_layout(&options, &layout) != VSR_OK) {
        return NULL;
    }
    memory = aligned_alloc(layout.alignment,
                           (layout.size + layout.alignment - 1) /
                               layout.alignment * layout.alignment);
    /* No two clients ever may have the same incarnation. 128 random bits see to
     * that, without a file to keep a number in. */
    if (memory == NULL ||
        vsr_client_init(memory, layout.size, &options, &c->logic) != VSR_OK ||
        getrandom(&incarnation, sizeof(incarnation), 0) !=
            (ssize_t)sizeof(incarnation) ||
        vsr_client_open(c->logic, incarnation, 1, &c->lane) != VSR_OK) {
        free(memory);
        return NULL;
    }
    return memory;
}

int kv_client(const struct sockaddr_in servers[KV_NODES])
{
    struct client c;
    void *memory;
    int status;

    memset(&c, 0, sizeof(c));
    c.fd = -1;
    for (uint32_t i = 0; i < KV_NODES; ++i) {
        c.servers[i].address = servers[i];
    }
    memory = open_lane(&c);
    if (memory == NULL) {
        fputs("kv client: can't start\n", stderr);
        return KV_FAILED;
    }
    status = answer_lines(&c);
    hang_up(&c);
    free(memory);
    return status;
}
