# Contracts of goal random-io-clients

Binding while the goal runs; gone when it lands. The design is
[clients-design.md](clients-design.md). Each section names the change that
makes it and the changes that read it.

## C1. io_world: an application, client submissions, READ_READY

Made by the io_world change; read by the clients family. In
`tests/lib/io_world.h`:

```c
struct mem_application; /* tests/lib/memory_cluster.h */

#define IOW_BODY_MAX 256u  /* Bytes of a COMMAND body iow_submit_request copies. */
#define IOW_RESULT_MAX 64u /* Bytes of an application's result per entry. */

/* Sees each READ_READY, with the application at fence->applied, before the
 * op completes; the fence is borrowed for the call. */
typedef void (*iow_read_ready)(struct iow_app *app,
                               const struct vsr_read_fence *fence);

struct iow_world {
    /* ...as now, and: */
    const struct mem_application *application; /* NULL: the digest
        application. Read at each attach: a replica attached while it is set
        runs it. */
    iow_read_ready read_ready; /* NULL: none. */
};

struct iow_app {
    /* ...as now, and: */
    void *state; /* iow.application's state of this replica; NULL with the
                    digest application. */
};

/* Submits `request`, a COMMAND whose body is a struct vsr_blob of at most
 * IOW_BODY_MAX bytes, to app's replica. The request and every byte of its
 * body are copied into a lease, so the caller's may change at once. Returns
 * its route: each REPLY to it reaches iow.reply with that route. */
uint64_t iow_submit_request(struct iow_app *app,
                            const struct vsr_request *request);
/* Submits a VSR_EVENT_CLIENT_QUERY for `client`; returns its route. */
uint64_t iow_client_query(struct iow_app *app, struct vsr_id client);
/* Submits a VSR_EVENT_READ of a copy of `barrier`; returns its cookie, which
 * the READ_READY's fence names and a refusing REPLY's route is. */
uint64_t iow_read_barrier(struct iow_app *app,
                          const struct vsr_read_barrier *barrier);
```

Behaviour the clients family relies on (clients-design.md section 1):

- With `iow.application` set, a COMMAND's result is `apply`'s, with code and
  up to `min(result_bytes, IOW_RESULT_MAX)` bytes; the digest still folds
  every COMMAND, and the history's digest, client and number per op are as
  now.
- W3 compares op, code and result bytes of every reply to one request.
- CAPTURE, FETCH, SNAPSHOT_SYNC, INSTALL, DROP, crash and restart carry the
  application's image and state as section 1 says; `app->state` is valid
  while the replica is attached, and reset (genesis) after a crash.
- READ_READY: `app->applied_op == fence->applied`, checked; `iow.read_ready`
  runs before the completion.
- `iow_request`, `iow_read` and every existing call behave as now;
  `iow_read` may become a wrapper of `iow_read_barrier`.
- Replies keep arriving through `iow.reply(app, route, reply)`, refusals of
  reads included, with the cookie as route.

## C2. tests/lib/linearize: per-key linearizability

Made by the checker change; read by the clients family. In
`tests/lib/linearize.h`:

```c
#define LIN_TEXT 64u        /* Bytes of a command, value or result, NUL included. */
#define LIN_WINDOW 16u      /* Most operations of one key open at once. */
#define LIN_NEVER UINT64_MAX /* `returned` of an operation with no response. */

/* One key's value: absent, or text. */
struct lin_value {
    bool present;
    char text[LIN_TEXT];
};

/* The sequential model: what `command` does to one key's value, and the
 * result and code it gives. Pure: the same inputs, the same outputs. */
typedef void (*lin_model)(void *ctx, const struct lin_value *before,
                          const char *command, struct lin_value *after,
                          char result[LIN_TEXT], int32_t *code);

struct lin_op {
    uint32_t key;      /* Operations of different keys are checked apart. */
    uint64_t invoked;  /* When the client began it. */
    uint64_t returned; /* When its response arrived; LIN_NEVER: none came,
                          and it took effect once at some time after
                          `invoked`, or never. */
    bool known;        /* Its result and code are known; false: it completed
                          with a result unknown. Unused with LIN_NEVER. */
    char command[LIN_TEXT];
    char result[LIN_TEXT];
    int32_t code;
};

struct lin_failure {
    uint32_t key;     /* The key whose history failed. */
    size_t op;        /* Index in the caller's array of an operation the
                         search could not place, for the message. */
    uint32_t open;    /* With -1: the most operations it found open at once. */
};

/* Whether every key's operations, starting from an absent value, have a
 * sequential order that respects real time (an operation precedes another
 * when it returned strictly before the other was invoked; equal times are
 * concurrent), in which each operation that took effect has the model's
 * result and code when they are known. Returns 0 when linearizable, 1 when
 * not, and -1 when a key has more than LIN_WINDOW operations open at one
 * instant (an operation is open from `invoked` to `returned`); fills
 * *failure on 1 and -1. `ops` may be in any order and is not changed. */
int lin_check(const struct lin_op *ops, size_t count, lin_model model,
              void *ctx, struct lin_failure *failure);
/* Prints the operations of `key`, in invocation order, one per line. */
void lin_print(FILE *out, const struct lin_op *ops, size_t count,
               uint32_t key);
```

## C3. iocluster's identities and bounds

Made and read by the clients family; the io_world change keeps them
working.

- Library incarnations are `iow_client(n)`, n from `IOC_CLIENTS + 1` to
  `IOC_CLIENTS + IOC_INCARNATIONS` (9 to 24): `lo` below 64, as
  `iow_check_answers` needs, and apart from the base's clients 1 to 8.
- Under flag 256 the store's `max_clients` is `IOC_CLIENTS +
  IOC_INCARNATIONS`.
- `IOC_OPEN_MAX` is 12, below `LIN_WINDOW`.
