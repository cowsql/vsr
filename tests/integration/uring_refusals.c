/* vsr_io_uring_init's refusals of a kernel it cannot run on
 * (decisions/io-uring-baseline: -ENOSYS for a kernel without io_uring or
 * lacking a feature init's checks cover, which stop short of the baseline,
 * open/uring-baseline-unchecked-features), tested on a current kernel. Each
 * scenario runs in a forked child whose main thread carries a seccomp filter
 * over io_uring_setup and IORING_REGISTER_PROBE, the two calls that tell a
 * kernel's version:
 *
 * - A kernel without io_uring (CONFIG_IO_URING=n, or before 5.1): the
 *   filter fails io_uring_setup with ENOSYS (SECCOMP_RET_ERRNO), and with
 *   EPERM for io_uring disabled by sysctl; both pass through unchanged.
 * - An older kernel: the filter hands the calls to a supervisor thread of
 *   the same process (SECCOMP_RET_USER_NOTIF; the thread predates the
 *   filter, so its own calls reach the kernel), which answers them as that
 *   kernel would: it refuses setup flags the kernel does not know with
 *   EINVAL, creates a real ring and cuts its feature bits down to the
 *   kernel's, or writes the kernel's opcode table in place of the probe.
 *
 * The kernels emulated: Linux 6.1 (setup flags up to DEFER_TASKRUN, so
 * NO_SQARRAY is refused; features up to LINKED_FILE), 6.11 (every setup
 * flag; features up to RECVSEND_BUNDLE, no MIN_TIMEOUT), 6.14 (every
 * feature; opcodes up to LISTEN, no READV_FIXED or WRITEV_FIXED), and a
 * kernel built without networking (the full table with the socket
 * opcodes unsupported). Each must be refused with -ENOSYS, closing every
 * descriptor it opened; a real refusal of the options (an SQPOLL CPU that
 * does not exist) must stay -EINVAL.
 *
 * The same means fail a working ring's io_uring_enter calls, which a real
 * kernel fails only under memory pressure or a bug: a filter installed after
 * init hands every enter to a supervisor thread, which answers the kinds of
 * enter a scenario names with its errno, or with 0 (nothing consumed), and
 * lets every other run (SECCOMP_USER_NOTIF_FLAG_CONTINUE). The kinds are told
 * apart by their flags: a mid-batch flush submits without GETEVENTS, a
 * batch's last enter and reap's carry GETEVENTS alone, a wait EXT_ARG too.
 * These scenarios pin submit_and_wait's *taken and which ring errors are
 * kept (engine-shortage section 3, uring.md "Failure handling") on a ring
 * without SQPOLL; the SQ_WAIT of an SQPOLL ring, which waits on the SQ
 * thread's timing, is not covered.
 *
 * Exits 77 when the kernel has no usable io_uring or seccomp user
 * notification. */
#define _GNU_SOURCE
#include "config.h"

#include "io/uring.h" /* The UAPI: setup flags, features, the probe. */
#include "lib/check.h"
#include "vsr-io.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SKIP 77

/* Setup flags and feature bits by kernel version, from the UAPI header's
 * history: DEFER_TASKRUN (bit 13) is the newest flag 6.1 knows,
 * LINKED_FILE (bit 12) its newest feature, RECVSEND_BUNDLE (bit 14) the
 * newest feature of 6.11; LISTEN is the last opcode of 6.14. */
#define LINUX_6_1_SETUP_FLAGS ((IORING_SETUP_DEFER_TASKRUN << 1) - 1)
#define LINUX_6_1_FEATURES ((IORING_FEAT_LINKED_FILE << 1) - 1)
#define LINUX_6_11_FEATURES ((IORING_FEAT_RECVSEND_BUNDLE << 1) - 1)
#define LINUX_6_14_OP_LAST (IORING_OP_LISTEN + 1)

/* What the filter does with io_uring_setup and with a probe. */
enum action { PASS, FAIL_ENOSYS, FAIL_EPERM, NOTIFY };

/* The kernel the supervisor plays. */
struct kernel {
    uint32_t setup_flags; /* Setup flags it knows. */
    uint32_t features;    /* Feature bits it reports. */
    uint32_t op_last;     /* 0: the probe is not intercepted. */
    bool without_net;     /* Socket opcodes reported unsupported. */
};

static struct kernel kernel;
static int listener_pipe[2];
static atomic_uint notified; /* Calls the supervisor answered. */

static struct vsr_io_uring_options options(void)
{
    struct vsr_io_uring_options o;

    memset(&o, 0, sizeof(o));
    o.sq_entries = 8;
    o.cq_entries = 16;
    o.file_slots = 4;
    o.buffer_regions = 1;
    o.sqpoll_cpu = UINT32_MAX;
    return o;
}

/* Initializes an executor with `o`, returning init's result; the
 * executor is deinitialized again when init succeeded. */
static int try_init(const struct vsr_io_uring_options *o)
{
    struct vsr_io_need need;
    struct vsr_io_executor ex;
    void *memory;
    int rc;

    CHECK(vsr_io_uring_layout(o, &need) == VSR_OK);
    memory = aligned_alloc(need.alignment, (need.size + need.alignment - 1) &
                                               ~(need.alignment - 1));
    CHECK(memory != NULL);
    rc = vsr_io_uring_init(memory, need.size, o, &ex);
    if (rc == 0) {
        vsr_io_uring_deinit(&ex);
    }
    free(memory);
    return rc;
}

static int open_descriptors(void)
{
    int count = 0;

    for (int fd = 0; fd < 1024; ++fd) {
        count += fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
    }
    return count;
}

static bool is_socket_opcode(uint32_t op)
{
    return op == IORING_OP_SOCKET || op == IORING_OP_CONNECT ||
           op == IORING_OP_BIND || op == IORING_OP_LISTEN ||
           op == IORING_OP_ACCEPT || op == IORING_OP_RECV ||
           op == IORING_OP_SEND || op == IORING_OP_SEND_ZC ||
           op == IORING_OP_SENDMSG_ZC || op == IORING_OP_SHUTDOWN;
}

/* io_uring_setup as the emulated kernel answers it. The arguments are
 * the main thread's, in this address space. */
static void answer_setup(const struct seccomp_notif *req,
                         struct seccomp_notif_resp *resp)
{
    /* NOLINTNEXTLINE(performance-no-int-to-ptr): a syscall's pointer */
    struct io_uring_params *params = (void *)(uintptr_t)req->data.args[1];
    struct io_uring_params copy = *params;
    long fd;

    if (copy.flags & ~kernel.setup_flags) {
        resp->error = -EINVAL;
        return;
    }
    fd = syscall(SYS_io_uring_setup, (unsigned)req->data.args[0], &copy);
    if (fd < 0) {
        resp->error = -errno;
        return;
    }
    copy.features &= kernel.features;
    *params = copy;
    resp->val = fd;
}

/* IORING_REGISTER_PROBE as the emulated kernel answers it: its opcode
 * count, every opcode supported unless it needs networking. */
static void answer_probe(const struct seccomp_notif *req,
                         struct seccomp_notif_resp *resp)
{
    /* NOLINTNEXTLINE(performance-no-int-to-ptr): a syscall's pointer */
    unsigned char *memory = (void *)(uintptr_t)req->data.args[2];
    uint32_t count = (uint32_t)req->data.args[3];
    struct io_uring_probe probe;
    struct io_uring_probe_op op;

    if (count > kernel.op_last) {
        count = kernel.op_last;
    }
    memset(&probe, 0, sizeof(probe));
    probe.last_op = (uint8_t)(kernel.op_last - 1);
    probe.ops_len = (uint8_t)count;
    memcpy(memory, &probe, sizeof(probe));
    for (uint32_t i = 0; i < count; ++i) {
        memset(&op, 0, sizeof(op));
        op.op = (uint8_t)i;
        if (!(kernel.without_net && is_socket_opcode(i))) {
            op.flags = IO_URING_OP_SUPPORTED;
        }
        memcpy(memory + offsetof(struct io_uring_probe, ops) + i * sizeof(op),
               &op, sizeof(op));
    }
    resp->val = 0;
}

static void *supervise(void *arg)
{
    int listener;

    (void)arg;
    CHECK(read(listener_pipe[0], &listener, sizeof(listener)) ==
          (ssize_t)sizeof(listener));
    if (listener < 0) {
        return NULL; /* The filter answers alone. */
    }
    for (;;) {
        struct seccomp_notif req;
        struct seccomp_notif_resp resp;

        memset(&req, 0, sizeof(req));
        if (ioctl(listener, SECCOMP_IOCTL_NOTIF_RECV, &req) != 0) {
            CHECK(errno == EINTR || errno == ENOENT);
            continue;
        }
        memset(&resp, 0, sizeof(resp));
        resp.id = req.id;
        if (req.data.nr == SYS_io_uring_setup) {
            answer_setup(&req, &resp);
        } else {
            answer_probe(&req, &resp);
        }
        atomic_fetch_add(&notified, 1u);
        CHECK(ioctl(listener, SECCOMP_IOCTL_NOTIF_SEND, &resp) == 0);
    }
    return NULL;
}

static uint32_t action_of(enum action action)
{
    switch (action) {
    case FAIL_ENOSYS:
        return SECCOMP_RET_ERRNO | (uint32_t)ENOSYS;
    case FAIL_EPERM:
        return SECCOMP_RET_ERRNO | (uint32_t)EPERM;
    case NOTIFY:
        return SECCOMP_RET_USER_NOTIF;
    case PASS:
        break;
    }
    return SECCOMP_RET_ALLOW;
}

/* Filters this thread's io_uring_setup and its IORING_REGISTER_PROBE
 * (through the registered ring or not); returns the listener descriptor
 * with NOTIFY, else -1. Exits SKIP where seccomp is unavailable. */
static int install_filter(enum action setup, enum action probe)
{
    /* The opcode's low 32 bits; the register opcode is 32-bit. */
    const uint32_t opcode_at =
        (uint32_t)offsetof(struct seccomp_data, args[1]) +
        (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ ? 4u : 0u);
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_setup, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, action_of(setup)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_register, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, opcode_at),
        BPF_STMT(BPF_ALU | BPF_AND | BPF_K,
                 ~(uint32_t)IORING_REGISTER_USE_REGISTERED_RING),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IORING_REGISTER_PROBE, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, action_of(probe)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {
        .len = (unsigned short)(sizeof(code) / sizeof(code[0])),
        .filter = code,
    };
    bool notify = setup == NOTIFY || probe == NOTIFY;
    long rc;

    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    rc = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                 notify ? SECCOMP_FILTER_FLAG_NEW_LISTENER : 0, &program);
    if (rc < 0) {
        printf("  seccomp: %s\n", strerror(errno));
        _exit(SKIP);
    }
    return notify ? (int)rc : -1;
}

/* Runs init under the filter and the emulated kernel; returns its result
 * after checking that the emulation was consulted and that the refusal
 * left no descriptor open. */
static int refused_init(enum action setup, enum action probe)
{
    struct vsr_io_uring_options o = options();
    pthread_t supervisor;
    int before;
    int rc;

    CHECK(pipe(listener_pipe) == 0);
    CHECK(pthread_create(&supervisor, NULL, supervise, NULL) == 0);
    CHECK(pthread_detach(supervisor) == 0);
    {
        int listener = install_filter(setup, probe);

        CHECK(write(listener_pipe[1], &listener, sizeof(listener)) ==
              (ssize_t)sizeof(listener));
    }
    before = open_descriptors();
    rc = try_init(&o);
    CHECK(open_descriptors() == before);
    if (setup == NOTIFY || probe == NOTIFY) {
        CHECK(atomic_load(&notified) > 0);
    }
    return rc;
}

/* ------------------------------------------------------------------------
 * Failing a working ring's enter calls
 * --------------------------------------------------------------------- */

/* The kinds of io_uring_enter, by their flags. */
enum enter_kind {
    ENTER_FLUSH = 1u << 0,   /* Submits without GETEVENTS: a mid-batch flush. */
    ENTER_SQ_WAIT = 1u << 1, /* IORING_ENTER_SQ_WAIT. */
    ENTER_EVENTS = 1u << 2,  /* GETEVENTS alone: a last enter, or reap's. */
    ENTER_WAIT = 1u << 3     /* GETEVENTS | EXT_ARG: a wait. */
};

/* The supervisor's plan, set by the main thread while no enter is pending:
 * answer the next `fail_times` enters of `fail_kinds` with `fail_error`
 * (a negative errno; 0 answers "0 SQEs consumed" without running it). */
static atomic_uint fail_kinds;
static atomic_int fail_error;
static atomic_uint fail_times;
static atomic_uint fail_hits; /* Enters answered so. */

static void plan(uint32_t kinds, int error, uint32_t times)
{
    atomic_store(&fail_kinds, kinds);
    atomic_store(&fail_error, error);
    atomic_store(&fail_times, times);
    atomic_store(&fail_hits, 0u);
}

static uint32_t enter_kind(uint32_t flags)
{
    if (flags & IORING_ENTER_SQ_WAIT) {
        return ENTER_SQ_WAIT;
    }
    if (flags & IORING_ENTER_EXT_ARG) {
        return ENTER_WAIT;
    }
    if (flags & IORING_ENTER_GETEVENTS) {
        return ENTER_EVENTS;
    }
    return ENTER_FLUSH;
}

static void *supervise_enter(void *arg)
{
    int listener;

    (void)arg;
    CHECK(read(listener_pipe[0], &listener, sizeof(listener)) ==
          (ssize_t)sizeof(listener));
    for (;;) {
        struct seccomp_notif req;
        struct seccomp_notif_resp resp;
        uint32_t times;

        memset(&req, 0, sizeof(req));
        if (ioctl(listener, SECCOMP_IOCTL_NOTIF_RECV, &req) != 0) {
            CHECK(errno == EINTR || errno == ENOENT);
            continue;
        }
        memset(&resp, 0, sizeof(resp));
        resp.id = req.id;
        times = atomic_load(&fail_times);
        if (times > 0 && (atomic_load(&fail_kinds) &
                          enter_kind((uint32_t)req.data.args[3])) != 0) {
            atomic_store(&fail_times, times - 1u);
            atomic_fetch_add(&fail_hits, 1u);
            resp.error = atomic_load(&fail_error);
        } else {
            resp.flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        }
        if (ioctl(listener, SECCOMP_IOCTL_NOTIF_SEND, &resp) != 0) {
            CHECK(errno == ENOENT);
        }
    }
    return NULL;
}

/* A default ring (no SQPOLL) of 8 SQ entries whose enters the supervisor
 * sees from here on. Exits SKIP where seccomp is unavailable. */
static void open_supervised(struct vsr_io_executor *ex)
{
    struct vsr_io_uring_options o = options();
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_enter, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {
        .len = (unsigned short)(sizeof(code) / sizeof(code[0])),
        .filter = code,
    };
    struct vsr_io_need need;
    pthread_t supervisor;
    void *memory;
    long listener;

    o.cq_entries = 64;
    plan(0, 0, 0);
    CHECK(pipe(listener_pipe) == 0);
    CHECK(pthread_create(&supervisor, NULL, supervise_enter, NULL) == 0);
    CHECK(pthread_detach(supervisor) == 0);
    CHECK(vsr_io_uring_layout(&o, &need) == VSR_OK);
    memory = aligned_alloc(need.alignment, (need.size + need.alignment - 1) &
                                               ~(need.alignment - 1));
    CHECK(memory != NULL);
    CHECK(vsr_io_uring_init(memory, need.size, &o, ex) == 0);
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    listener = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                       SECCOMP_FILTER_FLAG_NEW_LISTENER, &program);
    if (listener < 0) {
        printf("  seccomp: %s\n", strerror(errno));
        _exit(SKIP);
    }
    {
        int fd = (int)listener;

        CHECK(write(listener_pipe[1], &fd, sizeof(fd)) == (ssize_t)sizeof(fd));
    }
    /* The memory stays: the scenario ends with _exit. */
}

static uint64_t clock_ns(void)
{
    struct timespec ts;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* `count` NOPs with user_data first, first + 1... */
static void nops(struct vsr_io_sqe *batch, uint32_t count, uint64_t first)
{
    memset(batch, 0, sizeof(*batch) * count);
    for (uint32_t i = 0; i < count; ++i) {
        batch[i].opcode = VSR_IO_SQE_NOP;
        batch[i].user_data = first + i;
    }
}

/* Reaps until user_data first..first + count - 1 have each completed once,
 * with 0; nothing else completes. */
static void collect_nops(const struct vsr_io_executor *ex, uint64_t first,
                         uint32_t count)
{
    bool seen[64] = {false};
    uint32_t got = 0;
    uint64_t deadline = clock_ns() + 2000000000u;

    CHECK(count <= 64);
    while (got < count) {
        struct vsr_io_cqe cqes[64];
        uint32_t n;

        CHECK(clock_ns() < deadline);
        CHECK(ex->ops->submit_and_wait(ex->ctx, NULL, 0, NULL, 1, 0,
                                       clock_ns() + 100000000u) == 0);
        n = ex->ops->reap(ex->ctx, cqes, 64);
        for (uint32_t i = 0; i < n; ++i) {
            CHECK(cqes[i].user_data >= first &&
                  cqes[i].user_data < first + count);
            CHECK(!seen[cqes[i].user_data - first]);
            CHECK(cqes[i].result == 0);
            seen[cqes[i].user_data - first] = true;
            got++;
        }
    }
}

/* The batch of the mid-batch scenarios: six NOPs, a chain of four, ten
 * more. On the 8-entry SQ the chain does not fit after the six: the flush
 * before it is the first enter of the call. */
static void midbatch(struct vsr_io_sqe *batch, uint64_t first)
{
    nops(batch, 20, first);
    for (uint32_t i = 6; i < 9; ++i) {
        batch[i].flags = VSR_IO_SQE_LINK;
    }
}

/* ------------------------------------------------------------------------
 * Scenarios
 * --------------------------------------------------------------------- */

static void scenario_no_io_uring(void)
{
    CHECK(refused_init(FAIL_ENOSYS, PASS) == -ENOSYS);
}

static void scenario_io_uring_disabled(void)
{
    CHECK(refused_init(FAIL_EPERM, PASS) == -EPERM);
}

/* Refuses NO_SQARRAY at setup with EINVAL, the answer of every kernel
 * before 6.6; the executor must still tell an old kernel from bad
 * options. */
static void scenario_linux_6_1(void)
{
    kernel.setup_flags = LINUX_6_1_SETUP_FLAGS;
    kernel.features = LINUX_6_1_FEATURES;
    CHECK(refused_init(NOTIFY, PASS) == -ENOSYS);
}

/* Every setup flag, no MIN_TIMEOUT: the feature check refuses it. */
static void scenario_linux_6_11(void)
{
    kernel.setup_flags = UINT32_MAX;
    kernel.features = LINUX_6_11_FEATURES;
    CHECK(refused_init(NOTIFY, PASS) == -ENOSYS);
}

/* Every feature, no READV_FIXED: the probe refuses it. */
static void scenario_linux_6_14(void)
{
    kernel.op_last = LINUX_6_14_OP_LAST;
    CHECK(refused_init(PASS, NOTIFY) == -ENOSYS);
}

/* The current opcode table with the socket opcodes unsupported. */
static void scenario_without_net(void)
{
    kernel.op_last = IORING_OP_LAST;
    kernel.without_net = true;
    CHECK(refused_init(PASS, NOTIFY) == -ENOSYS);
}

/* The same probe answer with networking: the emulation itself is sound,
 * init succeeds and closes what it opened. */
static void scenario_current_probe(void)
{
    kernel.op_last = IORING_OP_LAST;
    CHECK(refused_init(PASS, NOTIFY) == 0);
}

/* The real kernel refusing the options: an SQPOLL thread on a CPU that
 * does not exist is -EINVAL, not an old kernel. */
static void scenario_bad_sqpoll_cpu(void)
{
    struct vsr_io_uring_options o = options();
    int before = open_descriptors();

    o.sqpoll_idle_ms = 10;
    o.sqpoll_cpu = 1u << 20;
    CHECK(try_init(&o) == -EINVAL);
    CHECK(open_descriptors() == before);
}

/* A mid-batch flush failing with a shortage or an environment errno, or
 * leaving the SQ short (-EBUSY, no SQPOLL): the call returns it with the
 * records placed taken, never part of a chain; they stay in the SQ, the
 * next call submits them and goes on, and nothing is kept. */
static void scenario_midbatch_refused(void)
{
    static const int errors[] = {-ENOMEM, -EAGAIN, -ECONNRESET, 0};
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[20];
    struct vsr_io_cqe cqe;
    uint64_t first = 1000;

    open_supervised(&ex);
    for (size_t e = 0; e < sizeof(errors) / sizeof(errors[0]); ++e) {
        uint32_t taken = UINT32_MAX;

        midbatch(batch, first);
        plan(ENTER_FLUSH, errors[e], 1);
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 20, &taken, 0, 0, 0) ==
              (errors[e] != 0 ? errors[e] : -EBUSY));
        CHECK(atomic_load(&fail_hits) == 1);
        CHECK(taken == 6);
        CHECK(ex.ops->reap(ex.ctx, &cqe, 1) == 0); /* Still in the SQ. */
        taken = UINT32_MAX;
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch + 6, 14, &taken, 0, 0, 0) ==
              0);
        CHECK(taken == 14);
        collect_nops(&ex, first, 20);
        first += 100;
    }
}

/* A programming errno at the same flush is kept: every later call returns
 * it, and reap still copies the CQ. */
static void scenario_midbatch_programming(void)
{
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[20];
    struct vsr_io_cqe cqe;
    uint32_t taken = UINT32_MAX;

    open_supervised(&ex);
    midbatch(batch, 1000);
    plan(ENTER_FLUSH, -EFAULT, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 20, &taken, 0, 0, 0) ==
          -EFAULT);
    CHECK(taken == 6);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch + 6, 14, &taken, 0, 0, 0) ==
          -EFAULT);
    CHECK(taken == 0);
    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, NULL, 0, 0, 0) == -EFAULT);
    CHECK(ex.ops->reap(ex.ctx, &cqe, 1) == 0);
}

/* The room for a PROVIDE record's NOP and the first chain is made before
 * the PROVIDE runs: when making it fails, the call took nothing and the
 * buffers are not in the ring (its tail, which the executor publishes in
 * the caller's memory, has not moved). */
static void scenario_provide_room(void)
{
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[9];
    struct vsr_io_buffer buffers[2];
    struct vsr_io_region region;
    unsigned char *ring_memory = aligned_alloc(4096, 4096);
    static unsigned char pool[2][64];
    uint16_t tail;
    uint32_t taken = UINT32_MAX;

    CHECK(ring_memory != NULL);
    open_supervised(&ex);
    region.base = ring_memory;
    region.size = 4096;
    CHECK(ex.ops->buffer_ring(ex.ctx, 3, 4, 0, &region) == 0);
    /* Fill the SQ: the ninth NOP's flush fails, eight stay in the SQ. */
    nops(batch, 9, 1000);
    plan(ENTER_FLUSH, -ENOMEM, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 9, &taken, 0, 0, 0) ==
          -ENOMEM);
    CHECK(taken == 8);
    /* A NOP, then a PROVIDE: the room for both fails to be made. */
    for (uint16_t i = 0; i < 2; ++i) {
        buffers[i].base = pool[i];
        buffers[i].length = sizeof(pool[i]);
        buffers[i].id = i;
    }
    nops(batch, 2, 1008);
    batch[1].opcode = VSR_IO_SQE_PROVIDE;
    batch[1].buffer_group = 3;
    batch[1].addr = buffers;
    batch[1].length = 2;
    plan(ENTER_FLUSH, -ENOMEM, 1);
    taken = UINT32_MAX;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) ==
          -ENOMEM);
    CHECK(atomic_load(&fail_hits) == 1);
    CHECK(taken == 0);
    memcpy(&tail, ring_memory + offsetof(struct io_uring_buf_ring, tail),
           sizeof(tail));
    CHECK(tail == 0);
    taken = UINT32_MAX;
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) == 0);
    CHECK(taken == 2);
    memcpy(&tail, ring_memory + offsetof(struct io_uring_buf_ring, tail),
           sizeof(tail));
    CHECK(tail == 2);
    collect_nops(&ex, 1000, 9); /* The PROVIDE does not complete. */
}

/* A batch's last enter: -EAGAIN and -EBUSY return 0 (completions must be
 * reaped first), -EINTR is entered again, another shortage or environment
 * errno is returned with every record taken; none is kept. A programming
 * errno is kept. */
static void scenario_last_enter(void)
{
    static const struct {
        int error;
        int returned;
    } cases[] = {{-EAGAIN, 0},
                 {-EBUSY, 0},
                 {-EINTR, 0},
                 {-ENOMEM, -ENOMEM},
                 {-EIO, -EIO}};
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[2];
    uint32_t taken;

    open_supervised(&ex);
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        nops(batch, 2, 1000 + 10 * c);
        plan(ENTER_EVENTS, cases[c].error, 1);
        taken = UINT32_MAX;
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) ==
              cases[c].returned);
        CHECK(atomic_load(&fail_hits) == 1);
        CHECK(taken == 2);
        collect_nops(&ex, 1000 + 10 * c, 2);
    }
    nops(batch, 2, 2000);
    plan(ENTER_EVENTS, -EINVAL, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) ==
          -EINVAL);
    CHECK(taken == 2);
    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, &taken, 0, 0, 0) == -EINVAL);
    CHECK(taken == 0);
}

/* The waits: -ETIME and -EINTR wait again, -EAGAIN and -EBUSY return 0,
 * another shortage or environment errno is returned with every record
 * taken and is not kept; a programming errno is kept. */
static void scenario_waits(void)
{
    static const struct {
        int error;
        int returned;
    } cases[] = {{-ETIME, 0}, {-EINTR, 0},        {-EAGAIN, 0},
                 {-EBUSY, 0}, {-ENOMEM, -ENOMEM}, {-ENETDOWN, -ENETDOWN}};
    struct vsr_io_executor ex;
    struct vsr_io_sqe nop;
    uint32_t taken;

    open_supervised(&ex);
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        uint64_t deadline = clock_ns() + 20000000u;

        nops(&nop, 1, 1000 + c);
        plan(ENTER_WAIT, cases[c].error, 1);
        taken = UINT32_MAX;
        /* The NOP completes at the last enter; a second is waited for. */
        CHECK(ex.ops->submit_and_wait(ex.ctx, &nop, 1, &taken, 2, 0,
                                      deadline) == cases[c].returned);
        CHECK(atomic_load(&fail_hits) == 1);
        CHECK(taken == 1);
        if (cases[c].error == -ETIME || cases[c].error == -EINTR) {
            CHECK(clock_ns() >= deadline); /* Waited on to the deadline. */
        }
        collect_nops(&ex, 1000 + c, 1);
    }
    nops(&nop, 1, 2000);
    plan(ENTER_WAIT, -EBADF, 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, &nop, 1, &taken, 2, 0,
                                  clock_ns() + 20000000u) == -EBADF);
    CHECK(taken == 1);
    CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, &taken, 0, 0, 0) == -EBADF);
}

/* reap's enter, made when deferred task work waits (an expired TIMEOUT):
 * a failure leaves what the CQ holds copied; any but a programming errno
 * is not kept. */
static void scenario_reap_enter(void)
{
    static const int errors[] = {-ENOMEM, -EIO, -EINVAL};
    struct vsr_io_executor ex;
    struct vsr_io_sqe batch[2];
    struct vsr_io_cqe cqes[4];

    open_supervised(&ex);
    for (size_t e = 0; e < sizeof(errors) / sizeof(errors[0]); ++e) {
        struct timespec pause = {0, 20000000};
        uint64_t first = 1000 + 10 * e;
        uint32_t taken;

        nops(batch, 2, first);
        batch[1].opcode = VSR_IO_SQE_TIMEOUT;
        batch[1].offset = 1000000; /* 1 ms */
        CHECK(ex.ops->submit_and_wait(ex.ctx, batch, 2, &taken, 0, 0, 0) == 0);
        CHECK(taken == 2);
        CHECK(nanosleep(&pause, NULL) == 0);
        plan(ENTER_EVENTS, errors[e], 1);
        CHECK(ex.ops->reap(ex.ctx, cqes, 4) == 1);
        CHECK(atomic_load(&fail_hits) == 1);
        CHECK(cqes[0].user_data == first && cqes[0].result == 0);
        if (errors[e] == -EINVAL) {
            CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, NULL, 0, 0, 0) ==
                  -EINVAL);
            break;
        }
        /* Not kept: the timeout's completion still arrives. */
        CHECK(ex.ops->submit_and_wait(ex.ctx, NULL, 0, NULL, 1, 0,
                                      clock_ns() + 1000000000u) == 0);
        CHECK(ex.ops->reap(ex.ctx, cqes, 4) == 1);
        CHECK(cqes[0].user_data == first + 1 && cqes[0].result == -ETIME);
    }
}

/* ------------------------------------------------------------------------
 * Driver
 * --------------------------------------------------------------------- */

struct scenario {
    const char *name;
    void (*run)(void);
};

static const struct scenario scenarios[] = {
    {"no_io_uring", scenario_no_io_uring},
    {"io_uring_disabled", scenario_io_uring_disabled},
    {"linux_6_1", scenario_linux_6_1},
    {"linux_6_11", scenario_linux_6_11},
    {"linux_6_14", scenario_linux_6_14},
    {"without_net", scenario_without_net},
    {"current_probe", scenario_current_probe},
    {"bad_sqpoll_cpu", scenario_bad_sqpoll_cpu},
    {"midbatch_refused", scenario_midbatch_refused},
    {"midbatch_programming", scenario_midbatch_programming},
    {"provide_room", scenario_provide_room},
    {"last_enter", scenario_last_enter},
    {"waits", scenario_waits},
    {"reap_enter", scenario_reap_enter},
};

int main(void)
{
    struct vsr_io_uring_options o = options();
    bool failed = false;
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);
    rc = try_init(&o);
    if (rc == -ENOSYS || rc == -EPERM) {
        printf("skip: no usable io_uring (%s)\n", strerror(-rc));
        return SKIP;
    }
    CHECK(rc == 0);
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); ++i) {
        int status;
        pid_t pid;

        fflush(stdout);
        pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            scenarios[i].run();
            /* _exit: the supervisor thread is still blocked. */
            _exit(0);
        }
        CHECK(waitpid(pid, &status, 0) == pid);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            printf("%s: PASS\n", scenarios[i].name);
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == SKIP) {
            printf("%s: SKIP\n", scenarios[i].name);
        } else {
            printf("%s: FAIL\n", scenarios[i].name);
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
