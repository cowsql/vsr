/* Public record -> SQE and CQE -> record translation, against SQEs in test
 * memory (no ring): every kernel opcode and flag combination, synchronous
 * PROVIDE and GETDENTS, fixed-buffer checks, and the borrowed-ring kit's
 * storage and registrar contract.
 *
 * A rejected record leaves a NOP injecting its errno into the chain
 * (tests/integration/uring_smoke checks that on a real ring).
 * Out-of-region FIXED_BUFFER records are rejected
 * here with -EFAULT, the errno the kernel would produce, so the failure
 * is deterministic and identical to the simulation's; zero-copy sends are
 * the exception and keep the kernel's check, because only a kernel failure
 * is followed by the NOTIF completion the contract promises. */
#define _GNU_SOURCE
#include "config.h"

#include "io/uring.h"
#include "lib/check.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define REGION_BYTES 4096u

static unsigned char region_memory[REGION_BYTES];
static unsigned char outside[64];
static struct vsr_io_uring_region regions[3];
static struct vsr_io_uring_direct directs[4];
static struct __kernel_timespec timespecs[1];
static struct msghdr msghdrs[1];
static struct io_uring_sqe fixture_sqe;
static struct vsr_io_ring fixture;

static void reset(void)
{
    memset(&fixture, 0, sizeof(fixture));
    memset(regions, 0, sizeof(regions));
    regions[0].base = region_memory;
    regions[0].size = REGION_BYTES;
    /* regions[1] registered but empty; index 2 is past the table. */
    fixture.buffers = regions;
    fixture.buffers_registered = 2;
    fixture.files_registered = 8;
    for (size_t i = 0; i < sizeof(directs) / sizeof(directs[0]); ++i) {
        directs[i].user_data = 0;
        directs[i].slot = -1;
    }
    fixture.directs = directs;
    fixture.directs_capacity = sizeof(directs) / sizeof(directs[0]);
    fixture.timespecs = timespecs;
    fixture.msghdrs = msghdrs;
    fixture.sqes = &fixture_sqe;
    fixture.sq_entries = 1;
}

static struct vsr_io_sqe rec(uint8_t opcode)
{
    struct vsr_io_sqe r;

    memset(&r, 0, sizeof(r));
    r.opcode = opcode;
    r.user_data = UINT64_C(0x0102030405060708);
    return r;
}

static int tr(struct vsr_io_sqe r, struct io_uring_sqe *sqe)
{
    /* Garbage first: translation must define every field it relies on. */
    memset(&fixture_sqe, 0xa5, sizeof(fixture_sqe));
    vsr_io_ring_prep(&fixture, &r, &fixture_sqe);
    *sqe = fixture_sqe; /* Only a snapshot for inspection. */
    return sqe->opcode == IORING_OP_NOP &&
                   sqe->nop_flags == IORING_NOP_INJECT_RESULT
               ? (int32_t)sqe->len
               : 0;
}

static int rejected(struct vsr_io_sqe r)
{
    struct io_uring_sqe sqe;
    int rc = tr(r, &sqe);

    CHECK(rc < 0 && sqe.opcode == IORING_OP_NOP &&
          sqe.nop_flags == IORING_NOP_INJECT_RESULT && sqe.fd == -1 &&
          sqe.user_data == r.user_data &&
          sqe.flags == ((r.flags & VSR_IO_SQE_LINK) ? IOSQE_IO_LINK : 0));
    return rc;
}

static uint64_t ptr(const void *p)
{
    return (uint64_t)(uintptr_t)p;
}

/* ------------------------------------------------------------------------
 * Every opcode, field by field
 * --------------------------------------------------------------------- */

static void test_nop(void)
{
    struct io_uring_sqe sqe;

    CHECK(tr(rec(VSR_IO_SQE_NOP), &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_NOP && sqe.flags == 0 &&
          sqe.user_data == UINT64_C(0x0102030405060708));

    struct vsr_io_sqe r = rec(VSR_IO_SQE_CLOSE);
    r.fd = -1;
    r.flags = VSR_IO_SQE_LINK | VSR_IO_SQE_SKIP_SUCCESS | VSR_IO_SQE_FIXED_FILE;
    CHECK(rejected(r) == -EBADF);
}

static void test_files_update(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r = rec(VSR_IO_SQE_FILES_UPDATE);
    int32_t fds[2] = {-1, -1};

    r.offset = 6;
    r.addr = fds;
    r.length = 2;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_FILES_UPDATE && sqe.fd == -1);
    CHECK(sqe.addr == ptr(fds) && sqe.len == 2 && sqe.off == 6);
    CHECK(sqe.flags == 0 && sqe.user_data == r.user_data);
    r.flags = VSR_IO_SQE_LINK;
    CHECK(tr(r, &sqe) == 0 && sqe.flags == IOSQE_IO_LINK);
    r.flags = VSR_IO_SQE_FIXED_FILE;
    CHECK(rejected(r) == -EINVAL);
    r.flags = 0;
    r.offset = 7; /* Beyond the eight registered slots. */
    CHECK(rejected(r) == -EINVAL);
    r.offset = 0;
    r.length = 0;
    CHECK(rejected(r) == -EINVAL);
    r.length = 1;
    r.addr = NULL;
    CHECK(rejected(r) == -EFAULT);
}

/* Register the group in the kit's tables without requiring a kernel ring. */
static void test_provide(void)
{
    struct io_uring_buf entries[2] = {0};
    struct vsr_io_uring_group groups[VSR_IO_URING_GROUPS] = {
        {.ring_memory = entries, .entries = 2, .group = 7, .registered = 1},
    };
    struct vsr_io_buffer buffers[2] = {
        {.base = outside, .length = 16, .id = 42},
        {.base = outside + 16, .length = 16, .id = 43},
    };
    struct vsr_io_sqe r = rec(VSR_IO_SQE_PROVIDE);
    struct io_uring_sqe sqe;

    fixture.groups = groups;
    fixture.register_fd = INT_MAX; /* Invalid; cached room avoids a call. */
    r.addr = buffers;
    r.length = 1;
    r.buffer_group = 8;
    CHECK(rejected(r) == -ENOENT);
    r.buffer_group = 7;
    r.addr = NULL;
    CHECK(rejected(r) == -EINVAL);
    r.addr = buffers;
    r.flags = VSR_IO_SQE_LINK;
    CHECK(rejected(r) == -EINVAL);
    CHECK(entries[0].addr == 0 && entries[0].resv == 0);

    r.flags = 0;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_NOP && sqe.user_data == r.user_data &&
          sqe.flags == IOSQE_CQE_SKIP_SUCCESS);
    CHECK(entries[0].addr == ptr(buffers[0].base) &&
          entries[0].len == buffers[0].length &&
          entries[0].bid == buffers[0].id);
    CHECK(entries[0].resv == 1); /* The shared tail overlays entry 0. */
    CHECK(entries[1].addr == 0);

    /* Without enough cached room the query on the invalid fd must fail,
     * whether or not this host allows io_uring calls. Nothing is published. */
    r.length = 2;
    int rc = rejected(r);
    CHECK(rc == -EBADF || rc == -EPERM || rc == -ENOSYS);
    CHECK(entries[0].resv == 1 && entries[1].addr == 0);
    reset();
}

static void test_getdents(void)
{
    char path[] = "uring-translate.XXXXXX";
    alignas(8) unsigned char bytes[256];
    struct vsr_io_sqe r = rec(VSR_IO_SQE_GETDENTS);
    struct io_uring_sqe sqe;
    const char name[] = "marker";

    CHECK(mkdtemp(path) != NULL);
    r.fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(r.fd >= 0);
    int fd = openat(r.fd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && close(fd) == 0);
    r.addr = ".";
    r.addr2 = bytes;
    r.length = sizeof(bytes);
    memset(bytes, 0xa5, sizeof(bytes));
    r.flags = VSR_IO_SQE_LINK;
    CHECK(rejected(r) == -EINVAL && bytes[0] == 0xa5);
    r.flags = 0;

    bool found = false;
    /* A read may end early; there are at most three entries in this dir. */
    for (unsigned read = 0; read < 3 && !found; ++read) {
        int result = tr(r, &sqe);

        CHECK(sqe.opcode == IORING_OP_NOP && sqe.user_data == r.user_data &&
              sqe.flags == 0 && sqe.nop_flags == IORING_NOP_INJECT_RESULT);
        CHECK(result > 0 && (size_t)result <= sizeof(bytes));
        for (size_t at = 0; at < (size_t)result;) {
            const size_t header = offsetof(struct vsr_io_dirent, name);
            struct vsr_io_dirent entry;

            CHECK((size_t)result - at > header);
            memcpy(&entry, bytes + at, header);
            CHECK(entry.length > header && entry.length <= (size_t)result - at);
            if (entry.length - header >= sizeof(name) &&
                memcmp(bytes + at + header, name, sizeof(name)) == 0) {
                found = true;
            }
            r.offset = (uint64_t)entry.position;
            at += entry.length;
        }
    }
    CHECK(found);
    r.addr = "missing";
    CHECK(rejected(r) == -ENOENT);
    CHECK(unlinkat(r.fd, name, 0) == 0 && close(r.fd) == 0 && rmdir(path) == 0);
}

static void test_read_write(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;
    struct vsr_io_vec vecs[2];

    r = rec(VSR_IO_SQE_READ);
    r.fd = 7;
    r.addr = outside;
    r.length = 16;
    r.offset = 4096;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_READ && sqe.fd == 7 &&
          sqe.addr == ptr(outside) && sqe.len == 16 && sqe.off == 4096 &&
          sqe.buf_index == 0);
    r.opcode = VSR_IO_SQE_WRITE;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_WRITE &&
          sqe.addr == ptr(outside) && sqe.len == 16 && sqe.off == 4096);

    /* Fixed: inside region 0, up to its last byte. */
    r = rec(VSR_IO_SQE_READ);
    r.flags = VSR_IO_SQE_FIXED_BUFFER;
    r.fd = 7;
    r.addr = region_memory + 100;
    r.length = REGION_BYTES - 100;
    r.offset = 8;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_READ_FIXED && sqe.buf_index == 0 &&
          sqe.addr == ptr(region_memory + 100) &&
          sqe.len == REGION_BYTES - 100 && sqe.off == 8);
    r.opcode = VSR_IO_SQE_WRITE;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_WRITE_FIXED);
    r.length = 0;
    r.addr = region_memory + REGION_BYTES; /* Empty, at the end. */
    CHECK(tr(r, &sqe) == 0);

    /* Outside the region, an empty index, past the table: -EFAULT. */
    r.addr = region_memory + 100;
    r.length = REGION_BYTES - 99;
    CHECK(rejected(r) == -EFAULT);
    r.addr = region_memory + REGION_BYTES + 1;
    r.length = 0;
    CHECK(rejected(r) == -EFAULT);
    r.addr = outside;
    r.length = 1;
    CHECK(rejected(r) == -EFAULT);
    r.addr = region_memory;
    r.buffer_index = 1;
    CHECK(rejected(r) == -EFAULT);
    r.buffer_index = 2;
    CHECK(rejected(r) == -EFAULT);
    r.buffer_index = 0;
    fixture.buffers_registered = 0;
    CHECK(rejected(r) == -EFAULT);
    reset();

    /* Vectors. */
    vecs[0].base = region_memory;
    vecs[0].length = 8;
    vecs[1].base = region_memory + 1024;
    vecs[1].length = 8;
    r = rec(VSR_IO_SQE_READV);
    r.fd = 3;
    r.addr = vecs;
    r.length = 2;
    r.offset = 512;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_READV && sqe.addr == ptr(vecs) &&
          sqe.len == 2 && sqe.off == 512);
    r.opcode = VSR_IO_SQE_WRITEV;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_WRITEV);
    r.flags = VSR_IO_SQE_FIXED_BUFFER;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_WRITEV_FIXED && sqe.buf_index == 0 &&
          sqe.addr == ptr(vecs) && sqe.len == 2);
    r.opcode = VSR_IO_SQE_READV;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_READV_FIXED);
    vecs[1].base = outside;
    CHECK(rejected(r) == -EFAULT);
    r.opcode = VSR_IO_SQE_WRITEV;
    CHECK(rejected(r) == -EFAULT);
    r.length = 1025;
    CHECK(rejected(r) == -EINVAL);
    r.flags = 0;
    CHECK(rejected(r) == -EINVAL);
    r.flags = VSR_IO_SQE_FIXED_BUFFER;
    r.length = 1;
    r.addr = NULL;
    CHECK(rejected(r) == -EFAULT);
}

static void test_files(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;
    struct statx stx;

    r = rec(VSR_IO_SQE_FSYNC);
    r.fd = 4;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_FSYNC && sqe.fd == 4 &&
          sqe.fsync_flags == 0);
    r.op_flags = VSR_IO_FSYNC_DATASYNC;
    CHECK(tr(r, &sqe) == 0 && sqe.fsync_flags == IORING_FSYNC_DATASYNC);
    r.op_flags = 2;
    CHECK(rejected(r) == -EINVAL);

    r = rec(VSR_IO_SQE_FALLOCATE);
    r.fd = 4;
    r.offset = 4096;
    r.length = 8192;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_FALLOCATE &&
          sqe.off == 4096 && sqe.addr == 8192 && sqe.len == 0);

    r = rec(VSR_IO_SQE_OPENAT);
    r.fd = AT_FDCWD;
    r.addr = "path";
    r.op_flags = O_RDWR | O_CREAT;
    r.length = 0600;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_OPENAT && sqe.fd == AT_FDCWD &&
          sqe.addr == ptr(r.addr) && sqe.open_flags == (O_RDWR | O_CREAT) &&
          sqe.len == 0600 && sqe.file_index == 0);
    r.flags = VSR_IO_SQE_DIRECT;
    r.fd2 = VSR_IO_SLOT_ALLOC;
    CHECK(tr(r, &sqe) == 0 && sqe.file_index == IORING_FILE_INDEX_ALLOC);
    CHECK(fixture.directs_count == 0);
    /* The kernel refuses O_CLOEXEC on a direct open: dropped, as the
     * SOCK_CLOEXEC of a direct accept. */
    r.op_flags = O_RDWR | O_CREAT | O_CLOEXEC;
    CHECK(tr(r, &sqe) == 0 && sqe.open_flags == (O_RDWR | O_CREAT) &&
          sqe.file_index == IORING_FILE_INDEX_ALLOC);
    r.flags = 0;
    CHECK(tr(r, &sqe) == 0 && sqe.open_flags == (O_RDWR | O_CREAT | O_CLOEXEC));
    r.flags = VSR_IO_SQE_DIRECT;
    r.op_flags = O_RDWR | O_CREAT;
    /* A named slot: the kernel completes with 0, so the executor keeps
     * (user_data, slot) to report the slot. */
    r.fd2 = 3;
    CHECK(tr(r, &sqe) == 0 && sqe.file_index == 4);
    CHECK(fixture.directs_count == 1 && directs[0].slot == 3 &&
          directs[0].user_data == r.user_data);
    r.flags |= VSR_IO_SQE_SKIP_SUCCESS; /* No completion to report. */
    ++r.user_data;
    CHECK(tr(r, &sqe) == 0 && fixture.directs_count == 1);
    r.flags = VSR_IO_SQE_DIRECT;
    r.fd2 = -7;
    CHECK(rejected(r) == -EINVAL);
    r.fd2 = 1;
    for (uint32_t i = 1; i < fixture.directs_capacity; ++i) {
        ++r.user_data;
        CHECK(tr(r, &sqe) == 0);
    }
    ++r.user_data;
    CHECK(rejected(r) == -EAGAIN); /* Table full. */
    reset();

    r = rec(VSR_IO_SQE_CLOSE);
    r.fd = 9;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_CLOSE && sqe.fd == 9 &&
          sqe.file_index == 0 && sqe.flags == 0);
    r.flags = VSR_IO_SQE_FIXED_FILE;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_CLOSE &&
          sqe.file_index == 10 && sqe.fd == 0 && sqe.flags == 0);
    r.fd = -1;
    CHECK(rejected(r) == -EBADF);

    r = rec(VSR_IO_SQE_RENAMEAT);
    r.fd = 5;
    r.addr = "old";
    r.addr2 = "new";
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_RENAMEAT && sqe.fd == 5 && sqe.len == 5 &&
          sqe.addr == ptr(r.addr) && sqe.addr2 == ptr(r.addr2) &&
          sqe.rename_flags == 0);

    r = rec(VSR_IO_SQE_UNLINKAT);
    r.fd = 5;
    r.addr = "name";
    r.op_flags = AT_REMOVEDIR;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_UNLINKAT && sqe.fd == 5 &&
          sqe.addr == ptr(r.addr) && sqe.unlink_flags == AT_REMOVEDIR);

    r = rec(VSR_IO_SQE_MKDIRAT);
    r.fd = 5;
    r.addr = "dir";
    r.length = 0755;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_MKDIRAT &&
          sqe.len == 0755 && sqe.addr == ptr(r.addr));

    r = rec(VSR_IO_SQE_STATX);
    r.fd = 5;
    r.addr = "file";
    r.addr2 = &stx;
    r.op_flags = AT_SYMLINK_NOFOLLOW;
    r.length = STATX_SIZE;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_STATX && sqe.addr == ptr(r.addr) &&
          sqe.off == ptr(&stx) && sqe.len == STATX_SIZE &&
          sqe.statx_flags == AT_SYMLINK_NOFOLLOW);
}

static void test_sockets(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;
    struct sockaddr_storage address;
    int value = 1;

    r = rec(VSR_IO_SQE_SOCKET);
    r.length = AF_INET6;
    r.op_flags = SOCK_STREAM;
    r.offset = IPPROTO_TCP;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_SOCKET && sqe.fd == AF_INET6 &&
          sqe.off == SOCK_STREAM && sqe.len == IPPROTO_TCP &&
          sqe.file_index == 0);
    r.flags = VSR_IO_SQE_DIRECT;
    r.fd2 = VSR_IO_SLOT_ALLOC;
    CHECK(tr(r, &sqe) == 0 && sqe.file_index == IORING_FILE_INDEX_ALLOC);
    r.fd2 = 0;
    CHECK(tr(r, &sqe) == 0 && sqe.file_index == 1);
    reset();

    r = rec(VSR_IO_SQE_CONNECT);
    r.fd = 6;
    r.addr = &address;
    r.length = 16;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_CONNECT &&
          sqe.addr == ptr(&address) && sqe.off == 16);
    r.opcode = VSR_IO_SQE_BIND;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_BIND &&
          sqe.addr == ptr(&address) && sqe.off == 16);
    r = rec(VSR_IO_SQE_LISTEN);
    r.fd = 6;
    r.length = 64;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_LISTEN && sqe.len == 64);

    r = rec(VSR_IO_SQE_ACCEPT);
    r.fd = 6;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_ACCEPT &&
          sqe.accept_flags == SOCK_CLOEXEC && sqe.ioprio == 0 &&
          sqe.file_index == 0);
    r.op_flags = VSR_IO_ACCEPT_MULTISHOT;
    CHECK(tr(r, &sqe) == 0 && (sqe.ioprio & IORING_ACCEPT_MULTISHOT));
    r.flags = VSR_IO_SQE_DIRECT;
    r.fd2 = VSR_IO_SLOT_ALLOC;
    CHECK(tr(r, &sqe) == 0 && (sqe.ioprio & IORING_ACCEPT_MULTISHOT) &&
          sqe.file_index == IORING_FILE_INDEX_ALLOC && sqe.accept_flags == 0);
    r.fd2 = 2; /* The kernel's multishot accept only allocates. */
    CHECK(rejected(r) == -EINVAL);
    r.fd2 = VSR_IO_SLOT_ALLOC;
    r.flags |= VSR_IO_SQE_SKIP_SUCCESS;
    CHECK(rejected(r) == -EINVAL);
    r.flags = VSR_IO_SQE_DIRECT;
    r.op_flags = 0;
    r.fd2 = 2;
    CHECK(tr(r, &sqe) == 0 && sqe.ioprio == 0 && sqe.file_index == 3);
    r.op_flags = 4;
    CHECK(rejected(r) == -EINVAL);
    reset();

    r = rec(VSR_IO_SQE_SHUTDOWN);
    r.fd = 6;
    r.length = SHUT_WR;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_SHUTDOWN &&
          sqe.len == SHUT_WR);

    r = rec(VSR_IO_SQE_SETSOCKOPT);
    r.fd = 6;
    r.op_flags = (uint32_t)IPPROTO_TCP << 16 | 1u;
    r.addr = &value;
    r.length = sizeof(value);
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_URING_CMD &&
          sqe.cmd_op == SOCKET_URING_OP_SETSOCKOPT && sqe.fd == 6 &&
          sqe.level == IPPROTO_TCP && sqe.optname == 1 &&
          sqe.optval == ptr(&value) && sqe.optlen == sizeof(value));
    /* GETSOCKOPT serves SOL_SOCKET only
     * (decisions/executor-conformance-cases). */
    r.opcode = VSR_IO_SQE_GETSOCKOPT;
    CHECK(rejected(r) == -EOPNOTSUPP);
    r.op_flags = (uint32_t)SOL_SOCKET << 16 | SO_KEEPALIVE;
    CHECK(tr(r, &sqe) == 0 && sqe.cmd_op == SOCKET_URING_OP_GETSOCKOPT &&
          sqe.level == SOL_SOCKET && sqe.optname == SO_KEEPALIVE);
}

static void test_recv(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;

    r = rec(VSR_IO_SQE_RECV);
    r.fd = 8;
    r.addr = outside;
    r.length = sizeof(outside);
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_RECV && sqe.addr == ptr(outside) &&
          sqe.len == sizeof(outside) && sqe.msg_flags == 0 && sqe.ioprio == 0 &&
          sqe.flags == 0);
    r.op_flags = VSR_IO_RECV_PEEK;
    CHECK(tr(r, &sqe) == 0 && sqe.msg_flags == MSG_PEEK);
    /* LINK: a short receive must fail the chain. */
    r.flags = VSR_IO_SQE_LINK;
    CHECK(tr(r, &sqe) == 0 && sqe.msg_flags == (MSG_PEEK | MSG_WAITALL) &&
          sqe.flags == IOSQE_IO_LINK);
    r.op_flags = 8;
    CHECK(rejected(r) == -EINVAL);

    /* FIXED_BUFFER: checked, then a plain receive (the kernel's RECV has
     * no fixed form). */
    r = rec(VSR_IO_SQE_RECV);
    r.flags = VSR_IO_SQE_FIXED_BUFFER;
    r.fd = 8;
    r.addr = region_memory;
    r.length = 64;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_RECV && sqe.ioprio == 0 &&
          sqe.addr == ptr(region_memory));
    r.addr = outside;
    CHECK(rejected(r) == -EFAULT);

    /* Provided buffers, single and multishot: selected at a delivery
     * (POLL_FIRST), so an empty ring never fails the arming. */
    r = rec(VSR_IO_SQE_RECV);
    r.flags = VSR_IO_SQE_BUFFER_SELECT;
    r.fd = 8;
    r.buffer_group = 7;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_RECV && sqe.addr == 0 &&
          sqe.flags == IOSQE_BUFFER_SELECT && sqe.buf_group == 7 &&
          sqe.ioprio == IORING_RECVSEND_POLL_FIRST);
    r.op_flags = VSR_IO_RECV_MULTISHOT | VSR_IO_RECV_PEEK;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.ioprio == (IORING_RECV_MULTISHOT | IORING_RECVSEND_POLL_FIRST) &&
          sqe.buf_group == 7 && sqe.flags == IOSQE_BUFFER_SELECT &&
          sqe.msg_flags == MSG_PEEK);
    r.flags |= VSR_IO_SQE_FIXED_FILE | VSR_IO_SQE_LINK;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.flags ==
          (IOSQE_BUFFER_SELECT | IOSQE_FIXED_FILE | IOSQE_IO_LINK));
    CHECK(sqe.msg_flags == MSG_PEEK); /* No WAITALL on multishot. */
    r.flags = VSR_IO_SQE_BUFFER_SELECT | VSR_IO_SQE_SKIP_SUCCESS;
    CHECK(rejected(r) == -EINVAL);
    r.flags = 0; /* Multishot needs provided buffers. */
    CHECK(rejected(r) == -EINVAL);
    r.flags = VSR_IO_SQE_BUFFER_SELECT | VSR_IO_SQE_FIXED_BUFFER;
    CHECK(rejected(r) == -EINVAL);
}

static void test_send(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;
    struct vsr_io_vec vecs[2];

    r = rec(VSR_IO_SQE_SEND);
    r.fd = 8;
    r.addr = outside;
    r.length = 10;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_SEND && sqe.addr == ptr(outside) &&
          sqe.len == 10 && sqe.msg_flags == MSG_NOSIGNAL && sqe.ioprio == 0);
    r.flags = VSR_IO_SQE_LINK;
    CHECK(tr(r, &sqe) == 0 && sqe.msg_flags == (MSG_NOSIGNAL | MSG_WAITALL));
    r.flags = 0;
    r.op_flags = 4;
    CHECK(rejected(r) == -EINVAL);

    vecs[0].base = region_memory;
    vecs[0].length = 4;
    vecs[1].base = region_memory + 10;
    vecs[1].length = 4;
    r = rec(VSR_IO_SQE_SEND);
    r.fd = 8;
    r.addr = vecs;
    r.length = 2;
    r.op_flags = VSR_IO_SEND_VECTORED;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_SEND &&
          sqe.ioprio == IORING_SEND_VECTORIZED && sqe.addr == ptr(vecs) &&
          sqe.len == 2);
    /* Plain send, FIXED_BUFFER: checked, then sent as plain memory. */
    r.flags = VSR_IO_SQE_FIXED_BUFFER;
    CHECK(tr(r, &sqe) == 0 && sqe.opcode == IORING_OP_SEND &&
          sqe.ioprio == IORING_SEND_VECTORIZED && sqe.buf_index == 0);
    vecs[1].base = outside;
    CHECK(rejected(r) == -EFAULT);
    r.op_flags = 0;
    r.addr = outside;
    r.length = 4;
    CHECK(rejected(r) == -EFAULT);
    r.op_flags = VSR_IO_SEND_VECTORED;
    r.length = 1025;
    CHECK(rejected(r) == -EINVAL);

    /* Zero copy: the region check is the kernel's. */
    vecs[1].base = region_memory + 10;
    r = rec(VSR_IO_SQE_SEND);
    r.fd = 8;
    r.addr = region_memory;
    r.length = 16;
    r.op_flags = VSR_IO_SEND_ZERO_COPY;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_SEND_ZC && sqe.ioprio == 0 &&
          sqe.msg_flags == MSG_NOSIGNAL && sqe.addr == ptr(region_memory) &&
          sqe.len == 16);
    r.flags = VSR_IO_SQE_FIXED_BUFFER | VSR_IO_SQE_FIXED_FILE;
    r.buffer_index = 1;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_SEND_ZC &&
          sqe.ioprio == IORING_RECVSEND_FIXED_BUF && sqe.buf_index == 1 &&
          sqe.flags == IOSQE_FIXED_FILE);
    r.addr = outside; /* Left to the kernel: -EFAULT, then NOTIF. */
    CHECK(tr(r, &sqe) == 0 && sqe.addr == ptr(outside));
    /* Vectored, not fixed: SEND_ZC with the vectorized flag. */
    r.flags = 0;
    r.addr = vecs;
    r.length = 2;
    r.op_flags = VSR_IO_SEND_ZERO_COPY | VSR_IO_SEND_VECTORED;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_SEND_ZC &&
          sqe.ioprio == IORING_SEND_VECTORIZED && sqe.addr == ptr(vecs) &&
          sqe.len == 2 && sqe.buf_index == 0 && sqe.msg_flags == MSG_NOSIGNAL);
    /* Vectored from a registered region: SENDMSG_ZC with a fixed buffer
     * and a msghdr from the per-slot table naming the vectors. */
    r.flags = VSR_IO_SQE_FIXED_BUFFER | VSR_IO_SQE_FIXED_FILE;
    r.buffer_index = 1;
    memset(msghdrs, 0xa5, sizeof(msghdrs));
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_SENDMSG_ZC &&
          sqe.ioprio == IORING_RECVSEND_FIXED_BUF &&
          sqe.addr == ptr(&msghdrs[0]) && sqe.len == 1 && sqe.off == 0 &&
          sqe.buf_index == 1 && sqe.msg_flags == MSG_NOSIGNAL &&
          sqe.flags == IOSQE_FIXED_FILE);
    CHECK(msghdrs[0].msg_iov == (struct iovec *)vecs &&
          msghdrs[0].msg_iovlen == 2 && msghdrs[0].msg_name == NULL &&
          msghdrs[0].msg_namelen == 0 && msghdrs[0].msg_control == NULL &&
          msghdrs[0].msg_controllen == 0 && msghdrs[0].msg_flags == 0);
    r.flags |= VSR_IO_SQE_LINK;
    CHECK(tr(r, &sqe) == 0 && sqe.msg_flags == (MSG_NOSIGNAL | MSG_WAITALL) &&
          sqe.flags == (IOSQE_FIXED_FILE | IOSQE_IO_LINK));
    r.flags |= VSR_IO_SQE_SKIP_SUCCESS;
    CHECK(rejected(r) == -EINVAL);
    /* Without msghdr storage the vectored fixed send cannot be issued. */
    r.flags = VSR_IO_SQE_FIXED_BUFFER;
    fixture.msghdrs = NULL;
    CHECK(rejected(r) == -EINVAL);
    reset();
}

static void test_timeouts(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;
    uint64_t target = 77;

    r = rec(VSR_IO_SQE_TIMEOUT);
    r.offset = UINT64_C(2500000000);
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_TIMEOUT && sqe.addr == ptr(&timespecs[0]) &&
          sqe.len == 1 && sqe.off == 0 && sqe.timeout_flags == 0);
    CHECK(timespecs[0].tv_sec == 2 && timespecs[0].tv_nsec == 500000000);
    r.op_flags = VSR_IO_TIMEOUT_ABSOLUTE;
    r.offset = UINT64_C(7000000001);
    CHECK(tr(r, &sqe) == 0 && sqe.timeout_flags == IORING_TIMEOUT_ABS);
    CHECK(timespecs[0].tv_sec == 7 && timespecs[0].tv_nsec == 1);
    r.op_flags = 2;
    CHECK(rejected(r) == -EINVAL);

    r = rec(VSR_IO_SQE_TIMEOUT_UPDATE);
    r.addr2 = &target;
    r.offset = 5;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_TIMEOUT_REMOVE && sqe.addr == 77 &&
          sqe.addr2 == ptr(&timespecs[0]) &&
          sqe.timeout_flags == IORING_TIMEOUT_UPDATE);
    CHECK(timespecs[0].tv_sec == 0 && timespecs[0].tv_nsec == 5);
    r.op_flags = VSR_IO_TIMEOUT_ABSOLUTE;
    CHECK(tr(r, &sqe) == 0 &&
          sqe.timeout_flags == (IORING_TIMEOUT_UPDATE | IORING_TIMEOUT_ABS));
    r.addr2 = NULL;
    CHECK(rejected(r) == -EINVAL);
    /* Without timespec storage nothing can be armed. */
    fixture.timespecs = NULL;
    r = rec(VSR_IO_SQE_TIMEOUT);
    CHECK(rejected(r) == -EINVAL);
    reset();
}

static void test_cancel(void)
{
    struct io_uring_sqe sqe;
    struct vsr_io_sqe r;

    r = rec(VSR_IO_SQE_CANCEL);
    r.offset = 1234;
    CHECK(tr(r, &sqe) == 0);
    CHECK(sqe.opcode == IORING_OP_ASYNC_CANCEL && sqe.addr == 1234 &&
          sqe.cancel_flags == 0);
    r.op_flags = VSR_IO_CANCEL_ALL;
    CHECK(tr(r, &sqe) == 0 && sqe.cancel_flags == IORING_ASYNC_CANCEL_ALL);
    r.op_flags = VSR_IO_CANCEL_BY_FD;
    r.fd = 12;
    CHECK(tr(r, &sqe) == 0 && sqe.fd == 12 &&
          sqe.cancel_flags == IORING_ASYNC_CANCEL_FD);
    r.op_flags = VSR_IO_CANCEL_BY_FD | VSR_IO_CANCEL_ALL;
    r.flags = VSR_IO_SQE_FIXED_FILE;
    CHECK(tr(r, &sqe) == 0 && sqe.flags == 0 &&
          sqe.cancel_flags ==
              (IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_FD_FIXED |
               IORING_ASYNC_CANCEL_ALL));
    r.op_flags = 4;
    CHECK(rejected(r) == -EINVAL);
}

/* ------------------------------------------------------------------------
 * Every opcode x every flag combination
 * --------------------------------------------------------------------- */

static struct vsr_io_vec sweep_vecs[1];
static uint64_t sweep_target = 1;

/* A record of `opcode` whose fields are valid under every flag, so that
 * the flags alone decide acceptance. */
static struct vsr_io_sqe sweep_record(uint8_t opcode)
{
    struct vsr_io_sqe r = rec(opcode);

    sweep_vecs[0].base = region_memory;
    sweep_vecs[0].length = 8;
    r.fd = 3;
    r.fd2 = VSR_IO_SLOT_ALLOC;
    switch ((enum vsr_io_sqe_opcode)opcode) {
    case VSR_IO_SQE_READV:
    case VSR_IO_SQE_WRITEV:
        r.addr = sweep_vecs;
        r.length = 1;
        break;
    case VSR_IO_SQE_TIMEOUT_UPDATE:
        r.addr2 = &sweep_target;
        break;
    case VSR_IO_SQE_SOCKET:
        r.length = AF_INET;
        r.op_flags = SOCK_STREAM;
        break;
    case VSR_IO_SQE_FILES_UPDATE: /* region_memory: zeroed descriptors. */
        r.addr = region_memory;
        r.length = 1;
        break;
    case VSR_IO_SQE_GETSOCKOPT: /* SOL_SOCKET is the only level served. */
        r.op_flags = (uint32_t)SOL_SOCKET << 16 | SO_KEEPALIVE;
        r.addr = region_memory;
        r.length = 8;
        break;
    case VSR_IO_SQE_NOP:
    case VSR_IO_SQE_READ:
    case VSR_IO_SQE_WRITE:
    case VSR_IO_SQE_FSYNC:
    case VSR_IO_SQE_FALLOCATE:
    case VSR_IO_SQE_OPENAT:
    case VSR_IO_SQE_CLOSE:
    case VSR_IO_SQE_RENAMEAT:
    case VSR_IO_SQE_UNLINKAT:
    case VSR_IO_SQE_MKDIRAT:
    case VSR_IO_SQE_STATX:
    case VSR_IO_SQE_CONNECT:
    case VSR_IO_SQE_BIND:
    case VSR_IO_SQE_LISTEN:
    case VSR_IO_SQE_ACCEPT:
    case VSR_IO_SQE_RECV:
    case VSR_IO_SQE_SEND:
    case VSR_IO_SQE_SHUTDOWN:
    case VSR_IO_SQE_SETSOCKOPT:
    case VSR_IO_SQE_TIMEOUT:
    case VSR_IO_SQE_CANCEL:
    case VSR_IO_SQE_PROVIDE:
    case VSR_IO_SQE_GETDENTS:
    default:
        r.addr = region_memory;
        r.length = 8;
        break;
    }
    return r;
}

static bool one_of(uint8_t opcode, const uint8_t *set, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (set[i] == opcode) {
            return true;
        }
    }
    return false;
}

static void test_sweep(void)
{
    static const uint8_t fixed_buffer[] = {VSR_IO_SQE_READ,  VSR_IO_SQE_WRITE,
                                           VSR_IO_SQE_READV, VSR_IO_SQE_WRITEV,
                                           VSR_IO_SQE_RECV,  VSR_IO_SQE_SEND};
    static const uint8_t direct[] = {VSR_IO_SQE_OPENAT, VSR_IO_SQE_SOCKET,
                                     VSR_IO_SQE_ACCEPT};
    uint32_t accepted = 0;

    for (uint32_t opcode = 0; opcode <= VSR_IO_SQE_GETDENTS + 1; ++opcode) {
        /* Standalone operations and their flags are tested separately. */
        if (opcode == VSR_IO_SQE_PROVIDE || opcode == VSR_IO_SQE_GETDENTS) {
            continue;
        }
        for (uint32_t flags = 0; flags < 128; ++flags) {
            struct vsr_io_sqe r = sweep_record((uint8_t)opcode);
            struct io_uring_sqe sqe;
            bool fixed = (flags & VSR_IO_SQE_FIXED_BUFFER) != 0;
            bool select = (flags & VSR_IO_SQE_BUFFER_SELECT) != 0;
            /* FILES_UPDATE takes no fixed file. */
            bool invalid = opcode > VSR_IO_SQE_GETDENTS || flags >= 64 ||
                           (opcode == VSR_IO_SQE_FILES_UPDATE &&
                            (flags & VSR_IO_SQE_FIXED_FILE)) ||
                           (select && opcode != VSR_IO_SQE_RECV) ||
                           (fixed && !one_of((uint8_t)opcode, fixed_buffer,
                                             sizeof(fixed_buffer))) ||
                           (fixed && select) ||
                           ((flags & VSR_IO_SQE_DIRECT) &&
                            !one_of((uint8_t)opcode, direct, sizeof(direct)));
            uint8_t expected = 0;
            int rc;

            reset();
            r.flags = (uint8_t)flags;
            rc = tr(r, &sqe);
            if (invalid) {
                CHECK(rc == -EINVAL && sqe.user_data == r.user_data &&
                      sqe.flags ==
                          (flags & VSR_IO_SQE_LINK ? IOSQE_IO_LINK : 0));
                continue;
            }
            CHECK(rc == 0);
            accepted++;
            CHECK(sqe.user_data == r.user_data);
            if (flags & VSR_IO_SQE_LINK) {
                expected |= IOSQE_IO_LINK;
            }
            if (flags & VSR_IO_SQE_SKIP_SUCCESS) {
                expected |= IOSQE_CQE_SKIP_SUCCESS;
            }
            if (select) {
                expected |= IOSQE_BUFFER_SELECT;
            }
            if ((flags & VSR_IO_SQE_FIXED_FILE) && opcode != VSR_IO_SQE_CLOSE &&
                opcode != VSR_IO_SQE_CANCEL) {
                expected |= IOSQE_FIXED_FILE;
            }
            CHECK(sqe.flags == expected);
            if (flags & VSR_IO_SQE_DIRECT) {
                CHECK(sqe.file_index == IORING_FILE_INDEX_ALLOC);
            }
        }
    }
    CHECK(accepted > 26 * 8);
}

/* ------------------------------------------------------------------------
 * CQE -> record
 * --------------------------------------------------------------------- */

static void test_cqe(void)
{
    struct io_uring_cqe cqe;
    struct vsr_io_cqe record;

    memset(&cqe, 0, sizeof(cqe));
    cqe.user_data = UINT64_C(0xff00000000000001);
    cqe.res = -ENOBUFS;
    memset(&record, 0xa5, sizeof(record));
    vsr_io_ring_cqe(&fixture, &cqe, &record);
    CHECK(record.user_data == cqe.user_data && record.result == -ENOBUFS &&
          record.flags == 0 && record.buffer_id == 0);

    cqe.res = 1500;
    cqe.flags = IORING_CQE_F_MORE | IORING_CQE_F_BUFFER |
                IORING_CQE_F_BUF_MORE | IORING_CQE_F_SOCK_NONEMPTY |
                (UINT32_C(0xbeef) << IORING_CQE_BUFFER_SHIFT);
    vsr_io_ring_cqe(&fixture, &cqe, &record);
    CHECK(record.result == 1500 && record.buffer_id == 0xbeef);
    CHECK(record.flags ==
          (VSR_IO_CQE_MORE | VSR_IO_CQE_BUFFER | VSR_IO_CQE_BUFFER_MORE));

    /* Upper bits without F_BUFFER are not a buffer id. */
    cqe.flags = IORING_CQE_F_MORE | (UINT32_C(7) << IORING_CQE_BUFFER_SHIFT);
    vsr_io_ring_cqe(&fixture, &cqe, &record);
    CHECK(record.flags == VSR_IO_CQE_MORE && record.buffer_id == 0);

    cqe.res = 0;
    cqe.flags = IORING_CQE_F_NOTIF;
    vsr_io_ring_cqe(&fixture, &cqe, &record);
    CHECK(record.result == 0 && record.flags == VSR_IO_CQE_NOTIF);
}

static void test_direct_completion(void)
{
    struct vsr_io_sqe r = rec(VSR_IO_SQE_OPENAT);
    struct io_uring_sqe sqe;
    struct vsr_io_cqe record;

    r.fd = AT_FDCWD;
    r.addr = "path";
    r.flags = VSR_IO_SQE_DIRECT;
    r.fd2 = 3;
    CHECK(tr(r, &sqe) == 0 && sqe.file_index == 4);
    /* The kernel can consume a slot before posting its completion. */
    ++r.user_data;
    r.fd2 = 5;
    CHECK(tr(r, &sqe) == 0 && sqe.file_index == 6);

    struct io_uring_cqe failed = {.user_data = r.user_data, .res = -ENOENT};
    const struct io_uring_cqe success = {.user_data = r.user_data - 1};
    vsr_io_ring_cqe(&fixture, &failed, &record);
    CHECK(record.user_data == failed.user_data && record.result == -ENOENT &&
          record.flags == 0 && record.buffer_id == 0);
    vsr_io_ring_cqe(&fixture, &success, &record);
    CHECK(record.user_data == success.user_data && record.result == 3 &&
          record.flags == 0 && record.buffer_id == 0);

    /* Both tags can now be reused by an ordinary operation. */
    r.opcode = VSR_IO_SQE_NOP;
    r.flags = 0;
    CHECK(tr(r, &sqe) == 0);
    failed.res = 0;
    vsr_io_ring_cqe(&fixture, &failed, &record);
    CHECK(record.result == 0);
    --r.user_data;
    CHECK(tr(r, &sqe) == 0);
    vsr_io_ring_cqe(&fixture, &success, &record);
    CHECK(record.result == 0);
}

static void test_ring_init(void)
{
    struct io_uring_sqe sqes[3];
    struct vsr_io_ring_options options = {
        .ring_fd = -1,
        .sq_entries = 3,
        .cq_entries = 2,
        .file_slots = 16,
        .buffer_regions = 3,
    };
    struct vsr_io_need need;
    struct vsr_io_ring *kit;
    void *storage;
    unsigned char *memory;

    /* Layout sizes caller tables only: there need not be a ring yet, and
     * the owner's minimum CQ:SQ ratio does not apply. */
    CHECK(vsr_io_ring_layout(&options, &need) == VSR_OK);
    CHECK(need.size > 0);
    CHECK(vsr_io_ring_layout(&options, NULL) == VSR_EINVAL);
    CHECK(vsr_io_ring_layout(NULL, &need) == VSR_EINVAL);
    options.cq_entries = 0;
    CHECK(vsr_io_ring_layout(&options, &need) == VSR_EINVAL);
    options.cq_entries = UINT32_MAX;
    CHECK(vsr_io_ring_layout(&options, &need) == VSR_ELIMIT);
    options.cq_entries = 2;

    CHECK(posix_memalign(&storage, need.alignment, need.size + 1) == 0);
    memory = storage;
    memset(memory, 0xa5, need.size + 1);
    options.sqes = sqes;
    CHECK(vsr_io_ring_init(memory, need.size, &options, &kit) == VSR_EINVAL);
    options.ring_fd = INT_MAX; /* Not an open fd: init must not check it. */
    options.sqes = NULL;
    CHECK(vsr_io_ring_init(memory, need.size, &options, &kit) == VSR_EINVAL);
    options.sqes = sqes;
    CHECK(vsr_io_ring_init(memory + 1, need.size, &options, &kit) ==
          VSR_EINVAL);
    CHECK(vsr_io_ring_init(memory, need.size - 1, &options, &kit) ==
          VSR_EINVAL);
    CHECK(vsr_io_ring_init(memory, need.size, &options, NULL) == VSR_EINVAL);
    CHECK(vsr_io_ring_init(memory, need.size, &options, &kit) == VSR_OK);
    CHECK(memory[need.size] == 0xa5);
    CHECK(kit->register_fd == options.ring_fd && kit->register_flags == 0);
    CHECK(kit->sq_entries == options.sq_entries);
    CHECK(kit->directs_capacity == options.cq_entries);
    CHECK(kit->directs[0].slot == -1 && kit->directs[1].slot == -1);

    /* Two prepared SQ slots must not share scratch space. */
    memset(sqes, 0xa5, sizeof(sqes));
    struct vsr_io_sqe timeout = rec(VSR_IO_SQE_TIMEOUT);
    timeout.offset = 10;
    vsr_io_ring_prep(kit, &timeout, &sqes[0]);
    timeout.offset = 20;
    vsr_io_ring_prep(kit, &timeout, &sqes[2]);
    CHECK(sqes[0].opcode == IORING_OP_TIMEOUT &&
          sqes[2].opcode == IORING_OP_TIMEOUT);
    const unsigned char *unused = (const unsigned char *)&sqes[1];
    for (size_t i = 0; i < sizeof(sqes[1]); ++i) {
        CHECK(unused[i] == 0xa5);
    }
    CHECK(sqes[0].addr == ptr(&kit->timespecs[0]));
    CHECK(sqes[2].addr == ptr(&kit->timespecs[2]));
    CHECK(kit->timespecs[0].tv_nsec == 10 && kit->timespecs[2].tv_nsec == 20);

    struct vsr_io_vec vecs[2] = {{.base = outside, .length = 1},
                                 {.base = outside + 1, .length = 2}};
    struct vsr_io_sqe send = rec(VSR_IO_SQE_SEND);
    send.flags = VSR_IO_SQE_FIXED_BUFFER;
    send.op_flags = VSR_IO_SEND_VECTORED | VSR_IO_SEND_ZERO_COPY;
    send.addr = &vecs[0];
    send.length = 1;
    vsr_io_ring_prep(kit, &send, &sqes[0]);
    send.addr = &vecs[1];
    vsr_io_ring_prep(kit, &send, &sqes[2]);
    CHECK(sqes[0].opcode == IORING_OP_SENDMSG_ZC &&
          sqes[2].opcode == IORING_OP_SENDMSG_ZC);
    CHECK(sqes[0].addr == ptr(&kit->msghdrs[0]) &&
          sqes[2].addr == ptr(&kit->msghdrs[2]));
    CHECK(ptr(kit->msghdrs[0].msg_iov) == ptr(&vecs[0]) &&
          ptr(kit->msghdrs[2].msg_iov) == ptr(&vecs[1]));

    /* FILES_UPDATE sees the caller's existing table size. */
    struct vsr_io_sqe update = rec(VSR_IO_SQE_FILES_UPDATE);
    int32_t fd = -1;
    update.addr = &fd;
    update.length = 1;
    update.offset = options.file_slots - 1;
    vsr_io_ring_prep(kit, &update, &sqes[1]);
    CHECK(sqes[1].opcode == IORING_OP_FILES_UPDATE);
    ++update.offset;
    vsr_io_ring_prep(kit, &update, &sqes[1]);
    CHECK(sqes[1].opcode == IORING_OP_NOP &&
          sqes[1].nop_flags == IORING_NOP_INJECT_RESULT &&
          (int32_t)sqes[1].len == -EINVAL);

    struct vsr_io_executor registrar = vsr_io_ring_registrar(kit);
    const struct vsr_io_executor_ops *ops = registrar.ops;

    CHECK(ops != NULL && ops->random != NULL && ops->update_buffer != NULL &&
          ops->buffer_ring != NULL);
    CHECK(ops->now == NULL && ops->submit_and_wait == NULL &&
          ops->reap == NULL && ops->register_files == NULL &&
          ops->update_file == NULL && ops->register_buffers == NULL &&
          ops->provide == NULL && ops->wake == NULL);
    CHECK(ops->update_buffer(registrar.ctx, options.buffer_regions, NULL) ==
          -EINVAL);
    /* In-range updates on a borrowed table go to the kernel, which may be
     * blocked or absent on the test host. It cannot update a closed fd. */
    int rc =
        ops->update_buffer(registrar.ctx, options.buffer_regions - 1, NULL);
    CHECK(rc == -EBADF || rc == -EPERM || rc == -ENOSYS);
    CHECK(ops->buffer_ring(registrar.ctx, 10, 0, 0, NULL) == -ENOENT);
    free(memory);
}

int main(void)
{
    test_ring_init();
    reset();
    test_nop();
    test_files_update();
    test_provide();
    test_getdents();
    test_read_write();
    test_files();
    test_sockets();
    test_recv();
    test_send();
    test_timeouts();
    test_cancel();
    test_sweep();
    test_cqe();
    test_direct_completion();
    return 0;
}
