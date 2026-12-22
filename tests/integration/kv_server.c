/* Check kv's outer loop against a scripted ring and engine events: a partial
 * submit, blocked request and completion prefixes, and a client ACCEPT first
 * reaped during cancellation. Use real descriptors and engine registrations
 * and check their ownership at teardown. At startup check the client socket's
 * SO_REUSEADDR and the engine's peer address, start mode and durability.
 * Check that store refusals keep their distinct diagnostics. No ring needed. */
#define _GNU_SOURCE
#include "config.h"

#include "kv-ring.h"
#include "kv-wire.h"
#include "kv.h"
#include "lib/check.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

enum scenario { LIVE, FATAL_ENTER, BAD_ATTACH, BAD_ENTROPY, NO_SETUP };
static enum scenario scenario;
static enum vsr_start_mode expected_start;
static enum vsr_durability expected_durability;
static enum vsr_io_store_refusal refusal;
static int setup_error;
static uint32_t entropy_calls;
static int signal_fd, listener, client, late_client;
static struct sockaddr_in expected_peer;
static bool attached;
static uint32_t polls, detaches;
static uint64_t polled_at;
static bool unsubmitted, stopped, cancelled;
static bool pool_registered, group_registered;
static struct vsr_io_sqe signal_read, late_accept;
static struct vsr_event retained_request, retained_complete;
static uint64_t results_lease[2];
static struct vsr_status status;
static unsigned char replica, core; /* Opaque handles for the scripted ops. */

/* The example learns the SQ depth when empty. Use a one-batch ring so that
 * one unsubmitted entry reproduces the precise batch-minus-one boundary. */
struct kv_ring {
    uint32_t capacity, pending, ready;
    struct vsr_io_sqe sqes[32];
    struct vsr_io_cqe cqes[2];
};
static struct kv_ring ring;

#define WRAP(fn) __typeof__(fn) __wrap_##fn
#define REAL(fn) __typeof__(fn) __real_##fn
WRAP(getrandom);
WRAP(signalfd);
REAL(signalfd);
WRAP(socket);
REAL(socket);
WRAP(vsr_io_init);
REAL(vsr_io_init);
WRAP(vsr_io_attach);
WRAP(vsr_io_detach);
WRAP(vsr_io_replica_core);
WRAP(vsr_io_replica_status);
WRAP(vsr_deinit);
WRAP(vsr_io_poll);
WRAP(vsr_io_complete);
WRAP(vsr_io_submit);
WRAP(vsr_io_prepare);

int __wrap_signalfd(int fd, const sigset_t *mask, int flags)
{
    signal_fd = __real_signalfd(fd, mask, flags);
    return signal_fd;
}

int __wrap_socket(int family, int type, int protocol)
{
    int fd = __real_socket(family, type, protocol);

    CHECK(fd >= 0 && listener == -1); /* kv opens only the client socket. */
    listener = fd;
    return fd;
}

/* The seeding call handles EINTR and a short read before attaching. A
 * hard failure must stop startup without registering any memory. */
ssize_t __wrap_getrandom(void *bytes, size_t size, unsigned int flags)
{
    CHECK(flags == 0 && scenario != NO_SETUP);
    entropy_calls++;
    switch (entropy_calls) {
    case 1:
        CHECK(size == 4 * sizeof(uint64_t));
        errno = EINTR;
        return -1;
    case 2:
        CHECK(size == 4 * sizeof(uint64_t));
        if (scenario == BAD_ENTROPY) {
            errno = EIO;
            return -1;
        }
        memset(bytes, 1, 3);
        return 3;
    case 3:
        CHECK(size == 4 * sizeof(uint64_t) - 3);
        break;
    default:
        CHECK(entropy_calls == 4 && group_registered);
        break; /* The core's separate incarnation draw. */
    }
    memset(bytes, 2, size);
    return (ssize_t)size;
}

static int pool(void *ctx, uint32_t index, const struct vsr_io_region *region)
{
    CHECK(ctx == &ring && index == 0 && pool_registered == (region == NULL));
    CHECK(scenario != BAD_ENTROPY && entropy_calls >= 3);
    CHECK(!group_registered);
    CHECK(scenario == BAD_ATTACH || region != NULL || cancelled);
    pool_registered = region != NULL;
    return 0;
}

static int group(void *ctx, uint16_t index, uint32_t entries, uint32_t flags,
                 const struct vsr_io_region *region)
{
    (void)index;
    (void)flags;
    CHECK(ctx == &ring && pool_registered);
    CHECK(group_registered == (region == NULL));
    CHECK((entries == 0) == (region == NULL));
    group_registered = region != NULL;
    return 0;
}

int kv_ring_open(struct kv_ring **out, uint32_t files, uint32_t buffers,
                 bool *no_ring)
{
    CHECK(signal_fd >= 0 && files != 0 && buffers == 2);
    *no_ring = scenario == NO_SETUP;
    *out = *no_ring ? NULL : &ring;
    return *no_ring ? -setup_error : 0;
}

struct vsr_io_registrar kv_ring_registrar(struct kv_ring *r)
{
    static const struct vsr_io_registrar_ops ops = {
        .update_buffer = pool,
        .buffer_ring = group,
    };

    return (struct vsr_io_registrar){.ctx = r, .ops = &ops};
}

int __wrap_vsr_io_init(const struct vsr_io_options *options,
                       const struct vsr_io_region *metadata,
                       const struct vsr_io_region *payload, struct vsr_io **out)
{
    struct sockaddr_in peer;
    int reuse = 0;
    socklen_t len = sizeof(reuse);

    CHECK(options->listen_count == 1 && options->listen != NULL);
    CHECK(options->listen[0].length == sizeof(peer));
    memcpy(&peer, &options->listen[0].sockaddr, sizeof(peer));
    CHECK(peer.sin_family == expected_peer.sin_family);
    CHECK(peer.sin_addr.s_addr == expected_peer.sin_addr.s_addr);
    CHECK(peer.sin_port == expected_peer.sin_port);
    CHECK(listener >= 0);
    CHECK(getsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, &len) == 0);
    CHECK(len == sizeof(reuse) && reuse == 1);
    return __real_vsr_io_init(options, metadata, payload, out);
}

int __wrap_vsr_io_attach(struct vsr_io *io,
                         const struct vsr_io_replica_options *options,
                         const struct vsr_io_region *metadata,
                         const struct vsr_io_region *tail,
                         struct vsr_io_replica **out)
{
    CHECK(io != NULL && options->path != NULL && metadata->base != NULL &&
          tail->base != NULL && group_registered);
    CHECK(options->core.durability == expected_durability);
    CHECK(options->core.start_mode == expected_start);
    attached = true;
    *out = scenario == BAD_ATTACH ? NULL : (void *)&replica;
    return scenario == BAD_ATTACH ? -EPERM : VSR_OK;
}

struct vsr *__wrap_vsr_io_replica_core(struct vsr_io_replica *r)
{
    CHECK((void *)r == &replica);
    return (void *)&core;
}

void __wrap_vsr_io_replica_status(const struct vsr_io_replica *r,
                                  struct vsr_status *out,
                                  struct vsr_io_store_status *store)
{
    CHECK((const void *)r == &replica && out == NULL);
    *store = (struct vsr_io_store_status){.refused = refusal};
}

int __wrap_vsr_io_detach(struct vsr_io_replica *r)
{
    CHECK((void *)r == &replica && group_registered && stopped);
    CHECK(polls == 10 + detaches);
    CHECK(ring.pending == (detaches == 0 ? 1u : 0u)); /* After publication. */
    return detaches++ == 0 ? VSR_EBUSY : VSR_OK;
}

int __wrap_vsr_deinit(struct vsr *v)
{
    CHECK((void *)v == &core && detaches == 2 && group_registered);
    return VSR_OK;
}

int __wrap_vsr_io_poll(struct vsr_io *io, uint64_t now, struct vsr_io_op *ops,
                       uint32_t capacity, uint32_t *count, uint32_t *flags)
{
    static const struct vsr_apply apply;
    static const struct vsr_membership membership;
    static const struct vsr_reply reply = {.request.number = 7,
                                           .membership = &membership};

    CHECK(io != NULL && capacity >= 1 && now >= polled_at);
    *count = 0;
    *flags = 0;
    polled_at = now;
    switch (++polls) {
    case 1:
        *flags = VSR_IO_POLL_MORE;
        break;
    case 6:
    case 7:
        ops[(*count)++] = (struct vsr_io_op){
            .kind = VSR_IO_OP_CORE,
            .op = {.type = VSR_OP_APPLY, .id = polls - 5, .data = &apply},
        };
        if (polls == 6) {
            CHECK(capacity >= 2);
            ops[(*count)++] =
                (struct vsr_io_op){.kind = VSR_IO_OP_STREAM_SERVE, .op.id = 42};
        }
        break;
    case 9:
        CHECK(capacity >= 5);
        for (uint32_t i = 0; i < 3; ++i) {
            ops[(*count)++] = (struct vsr_io_op){
                .kind = VSR_IO_OP_CORE,
                .op = {.type = VSR_OP_RELEASE,
                       .arg =
                           i == 2 ? retained_request.lease : results_lease[i]},
            };
        }
        ops[(*count)++] = (struct vsr_io_op){
            .kind = VSR_IO_OP_CORE,
            .op = {.type = VSR_OP_REPLY,
                   .id = 3,
                   .arg = retained_request.id,
                   .data = &reply},
        };
        /* Fall through: still have a client SEND ready and a signal READ
         * outstanding when the failure requests STOP. */
        __attribute__((fallthrough));
    case 10:
        status = (struct vsr_status){
            .state = polls == 9 ? VSR_STATE_FAILED : VSR_STATE_STOPPED,
            .failure.code = refusal == VSR_IO_STORE_NOT_REFUSED
                                ? VSR_FAILURE_STORAGE
                                : VSR_FAILURE_IDENTITY,
        };
        ops[(*count)++] = (struct vsr_io_op){
            .kind = VSR_IO_OP_STATUS,
            .op.data = &status,
        };
        break;
    case 12:
        *flags = VSR_IO_POLL_MORE; /* Still have to poll after close. */
        break;
    default:
        CHECK(polls <= 13);
        break;
    }
    return VSR_OK;
}

int __wrap_vsr_io_complete(struct vsr_io *io, const struct vsr_io_cqe *cqe,
                           uint32_t count)
{
    CHECK(io != NULL && count == 1 && polls == 7);
    CHECK(cqe->user_data == ring.sqes[0].user_data);
    CHECK(cqe->flags == VSR_IO_CQE_MORE);
    return VSR_OK;
}

int __wrap_vsr_io_submit(struct vsr_io *io, const struct vsr_io_event *events,
                         uint32_t count, uint32_t *taken)
{
    const struct vsr_event *e = &events[0].event;

    CHECK(io != NULL && (void *)events[0].replica == &replica && count != 0);
    *taken = 0;
    if (polls == 9) {
        CHECK(count == 2 && e->type == VSR_EVENT_COMPLETE && e->id == 3);
        CHECK(events[1].event.type == VSR_EVENT_STOP && !stopped);
        stopped = true;
        status = (struct vsr_status){0}; /* The poll's STATUS copy expired. */
        *taken = count;
        return VSR_OK;
    }
    switch (e->type) {
    case VSR_EVENT_COMPLETE:
        CHECK(polls >= 6 && polls <= 8 && e->id == (polls == 6 ? 1u : 2u));
        CHECK(e->lease != 0 && e->data != NULL);
        if (polls == 6) {
            CHECK(count == 2 && events[1].kind == VSR_IO_EVENT_COMPLETE);
            CHECK(events[1].event.id == 42 &&
                  events[1].event.status == VSR_IO_FAILED);
        }
        results_lease[e->id - 1] = e->lease;
        if (polls == 7) {
            CHECK(e->lease != results_lease[0]);
            retained_complete = *e;
            return VSR_AGAIN;
        }
        if (polls == 8) {
            CHECK(e->lease == retained_complete.lease &&
                  e->data == retained_complete.data);
        }
        break;
    case VSR_EVENT_REQUEST: {
        const struct vsr_request *request = e->data;

        CHECK((polls == 6 || polls == 8) && results_lease[polls == 8] != 0);
        CHECK(request->id.number == 7 && e->lease != 0);
        if (polls == 6) {
            retained_request = *e;
            return VSR_AGAIN;
        }
        CHECK(e->lease == retained_request.lease &&
              e->data == retained_request.data);
        break;
    }
    default:
        CHECK(false);
    }
    *taken = count;
    return VSR_OK;
}

int __wrap_vsr_io_prepare(struct vsr_io *io, uint64_t now,
                          struct vsr_io_sqe *records, uint32_t capacity,
                          uint32_t *count, uint64_t *deadline)
{
    CHECK(io != NULL && now == polled_at && polls != 1 && polls != 3);
    CHECK(polls != 6 && polls != 8 && polls != 9 && polls != 12);
    CHECK(capacity <= sizeof(ring.sqes) / sizeof(ring.sqes[0]));
    if (ring.capacity == 0) {
        ring.capacity = capacity;
    }
    *count = 0;
    *deadline = VSR_NO_DEADLINE;
    if (polls == 2 || polls == 10) {
        uint8_t owner = 1; /* What the example reserves for the engine. */

        records[(*count)++] = (struct vsr_io_sqe){
            .opcode = VSR_IO_SQE_NOP,
            .user_data = VSR_IO_USER_DATA(owner, 1),
        };
        if (polls == 10) {
            *deadline = now;
        }
    }
    return VSR_OK;
}

uint32_t kv_ring_room(const struct kv_ring *r)
{
    uint32_t depth = (uint32_t)(sizeof(r->sqes) / sizeof(r->sqes[0]));

    CHECK(r == &ring && r->pending <= depth);
    CHECK(r->capacity == 0 || depth == r->capacity);
    return depth - r->pending;
}

void kv_ring_publish(struct kv_ring *r, const struct vsr_io_sqe *records,
                     uint32_t count)
{
    CHECK(r == &ring && r->pending == 0);
    CHECK((polls == 2 && count == 3) || (polls == 4 && count == 2) ||
          ((polls == 5 || polls == 10) && count == 1));
    memcpy(r->sqes, records, (size_t)count * sizeof(*records));
    r->pending = count;
}

static void post(struct kv_ring *r, const struct vsr_io_sqe *sqe, int result)
{
    CHECK(r->ready < sizeof(r->cqes) / sizeof(r->cqes[0]));
    r->cqes[r->ready++] = (struct vsr_io_cqe){
        .user_data = sqe->user_data,
        .result = result,
    };
}

uint32_t kv_ring_reap(struct kv_ring *r, struct vsr_io_cqe *out,
                      uint32_t capacity)
{
    uint32_t count = r->ready;

    CHECK(r == &ring && capacity >= count);
    memcpy(out, r->cqes, (size_t)count * sizeof(*out));
    r->ready = 0;
    return count;
}

int kv_ring_enter(struct kv_ring *r, uint64_t deadline)
{
    const struct vsr_io_sqe *sqes = r->sqes;

    CHECK(r == &ring && r->ready <= sizeof(r->cqes) / sizeof(r->cqes[0]));
    switch (polls) {
    case 2:
        CHECK(r->pending == 3 && sqes[0].opcode == VSR_IO_SQE_NOP);
        CHECK(sqes[1].opcode == VSR_IO_SQE_READ && sqes[1].fd == signal_fd);
        CHECK(sqes[2].opcode == VSR_IO_SQE_ACCEPT && sqes[2].fd == listener);
        if (scenario == FATAL_ENTER) {
            return -EINVAL;
        }
        if (!unsubmitted) {
            unsubmitted = true;
            return 0; /* EAGAIN: not one SQE was consumed. */
        }
        signal_read = sqes[1];
        r->pending -= 2; /* The client's ACCEPT is still in the SQ. */
        return 0;
    case 3:
        CHECK(r->pending == 1 && deadline == polled_at);
        client = dup(listener);
        CHECK(client >= 0);
        post(r, &sqes[2], client);
        break;
    case 4:
        CHECK(r->pending == 2 && sqes[0].opcode == VSR_IO_SQE_SEND);
        CHECK(sqes[0].fd == client && sqes[1].opcode == VSR_IO_SQE_ACCEPT);
        post(r, &sqes[0], (int)sqes[0].length);
        late_accept = sqes[1];
        break;
    case 5: {
        const struct kv_request request = {.id = {.client.lo = 1, .number = 7}};
        CHECK(r->pending == 1 && sqes[0].opcode == VSR_IO_SQE_RECV);
        int bytes =
            (int)kv_write_request((void *)(uintptr_t)sqes[0].addr, &request);

        post(r, &sqes[0], bytes);
        break;
    }
    case 7: {
        const struct vsr_io_sqe engine = {
            .user_data = VSR_IO_USER_DATA(1, 123),
        };
        CHECK(r->pending == 0 && deadline == VSR_NO_DEADLINE);
        r->sqes[0] = engine;
        post(r, &engine, 19);
        r->cqes[0].flags = VSR_IO_CQE_MORE;
        break;
    }
    case 10:
        CHECK(r->pending == 1 && sqes[0].opcode == VSR_IO_SQE_NOP);
        CHECK(detaches == 1 && deadline == polled_at);
        break;
    case 13:
        CHECK(cancelled && r->pending == 0);
        break;
    default:
        CHECK(r->pending == 0 && deadline == polled_at);
        break;
    }
    r->pending = 0;
    return 0;
}

int kv_ring_cancel(struct kv_ring *r)
{
    CHECK(r == &ring && r->pending == 0 && detaches == 2 && polls == 13);
    CHECK(group_registered && !cancelled && signal_read.fd == signal_fd);
    CHECK(late_accept.opcode == VSR_IO_SQE_ACCEPT &&
          late_accept.fd == listener);
    late_client = dup(listener);
    CHECK(late_client >= 0);
    post(r, &late_accept,
         late_client); /* The accepted fd is first seen in drain. */
    post(r, &signal_read, -ECANCELED);
    cancelled = true;
    return 0;
}

void kv_ring_close(struct kv_ring *r)
{
    CHECK(!pool_registered && !group_registered);
    CHECK(scenario != FATAL_ENTER);
    if (scenario == NO_SETUP) {
        CHECK(r == NULL);
    } else {
        CHECK(r == &ring && r->pending == 0 && r->ready == 0);
        CHECK(scenario == BAD_ATTACH || scenario == BAD_ENTROPY || cancelled);
    }
}

static void closed(int fd)
{
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

static void serve(enum scenario mode, enum vsr_start_mode start_mode,
                  enum vsr_durability durability, int expected)
{
    const struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    struct kv_server_options options = {
        .node = 2,
        .directory = "unused",
        .start_mode = start_mode,
        .durability = durability,
        .clients = local,
        .peers = {local, local, local},
    };

    scenario = mode;
    expected_start = start_mode;
    expected_durability = durability;
    entropy_calls = 0;
    attached = false;
    signal_fd = listener = client = late_client = -1;
    /* Only node 2 has this endpoint, distinct from the client address too. */
    expected_peer = local;
    expected_peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK + 1u);
    expected_peer.sin_port = htons(7002);
    options.peers[1] = expected_peer;
    CHECK(kv_serve(&options) == expected);
    CHECK(attached == (mode == LIVE || mode == BAD_ATTACH));
    closed(signal_fd);
    if (mode != NO_SETUP) {
        closed(listener);
    }
    if (mode == LIVE) {
        CHECK(cancelled);
        closed(client);
        closed(late_client);
    }
}

static void run_and_check(enum scenario mode, enum vsr_start_mode start_mode,
                          enum vsr_durability durability,
                          enum vsr_io_store_refusal refused,
                          const char *message, const char *detail)
{
    int log_fds[2], status_code;
    char diagnostic[4096] = {0};
    const int expected = mode == FATAL_ENTER ? KV_FAILED : KV_DONE;
    pid_t pid;

    CHECK(pipe(log_fds) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        CHECK(dup2(log_fds[1], STDERR_FILENO) == STDERR_FILENO);
        (void)close(log_fds[0]);
        (void)close(log_fds[1]);
        refusal = refused;
        serve(mode, start_mode, durability, KV_FAILED);
        CHECK(mode != FATAL_ENTER); /* Must not return to userspace cleanup. */
        exit(KV_DONE);
    }
    (void)close(log_fds[1]);
    size_t used = 0;
    while (used < sizeof(diagnostic) - 1) {
        ssize_t more =
            read(log_fds[0], diagnostic + used, sizeof(diagnostic) - 1 - used);

        CHECK(more >= 0);
        if (more == 0) {
            break;
        }
        used += (size_t)more;
    }
    (void)close(log_fds[0]);
    CHECK(waitpid(pid, &status_code, 0) == pid);
    bool ok = WIFEXITED(status_code) && WEXITSTATUS(status_code) == expected &&
              strstr(diagnostic, message) != NULL &&
              (detail == NULL || strstr(diagnostic, detail) != NULL);

    if (!ok) {
        fputs(diagnostic, stderr);
    }
    CHECK(ok);
}

int main(void)
{
    setup_error = ENOSYS;
    serve(NO_SETUP, VSR_START_NEW, VSR_REPLICATED, KV_NO_RING);
    setup_error = EPERM;
    serve(NO_SETUP, VSR_START_NEW, VSR_REPLICATED, KV_NO_RING);
    run_and_check(BAD_ENTROPY, VSR_START_NEW, VSR_REPLICATED,
                  VSR_IO_STORE_NOT_REFUSED,
                  "the engine's seed:", strerror(EIO));
    serve(BAD_ATTACH, VSR_START_NEW, VSR_REPLICATED, KV_FAILED);
    serve(BAD_ATTACH, VSR_START_RECOVER, VSR_REPLICATED, KV_FAILED);
    serve(BAD_ATTACH, VSR_START_NEW, VSR_DURABLE, KV_FAILED);
    serve(BAD_ATTACH, VSR_START_RECOVER, VSR_DURABLE, KV_FAILED);
    run_and_check(FATAL_ENTER, VSR_START_NEW, VSR_REPLICATED,
                  VSR_IO_STORE_NOT_REFUSED,
                  "entering the ring:", strerror(EINVAL));
    run_and_check(LIVE, VSR_START_NEW, VSR_REPLICATED, VSR_IO_STORE_NOT_REFUSED,
                  "failed: the replica: storage", NULL);
    run_and_check(LIVE, VSR_START_NEW, VSR_DURABLE, VSR_IO_STORE_REFUSED_USED,
                  "failed: unused isn't empty: a node ran there", NULL);
    run_and_check(LIVE, VSR_START_RECOVER, VSR_DURABLE,
                  VSR_IO_STORE_REFUSED_CLUSTER, "failed: the replica: identity",
                  NULL);
    run_and_check(
        LIVE, VSR_START_RECOVER, VSR_REPLICATED,
        VSR_IO_STORE_REFUSED_DURABILITY,
        "incompatible durability mode: stored durable, requested replicated",
        NULL);
    run_and_check(
        LIVE, VSR_START_RECOVER, VSR_DURABLE, VSR_IO_STORE_REFUSED_DURABILITY,
        "incompatible durability mode: stored replicated, requested durable",
        NULL);
    puts("kv server: startup, record ordering, and cancellation checks passed");
    return 0;
}
