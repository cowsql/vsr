# io_uring executor

Covers: `src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`, `src/io/uapi/io_uring/zcrx.h`, `src/io/uapi/README.md`
Contract: `include/vsr-io.h`; `docs/development.md` (the kernel it needs)
Tests: `tests/unit/uring_translate.c`, `tests/integration/uring_smoke.c`, `tests/integration/uring_refusals.c`, `tests/integration/executor_conformance.c`

## Purpose

The executor is the seam between the library and the kernel
(decisions/executor-is-the-seam). `struct vsr_io_executor_ops` in
[`include/vsr-io.h`](../../../include/vsr-io.h) is its interface, chosen at
run time (decisions/runtime-executor-indirection). Two executors implement
it: the simulation ([sim.md](../sim.md)) and the one this document
describes, `vsr_io_uring_*` over one Linux io_uring instance. The
[overview](overview.md) places the seam in the architecture. The
[engine](engine.md) builds the records and consumes the completions.

This document holds three things:

- the platform baseline: the kernel the executor needs, and how it is
  reached without any io_uring library;
- how `src/io/uring.c` turns records into SQEs, waits, reaps, registers
  resources and tears the ring down;
- the executor contract: the semantics both executors implement, which
  `tests/integration/executor_conformance` checks over both.

## Invariants

1. **libc alone.** The executor calls `io_uring_setup`, `io_uring_enter`
   and `io_uring_register` through `syscall(2)`. Its only io_uring
   declarations are the vendored UAPI headers in `src/io/uapi`. Static
   assertions in `uring.c` pin the layout it relies on: the size of each
   io_uring structure it exchanges with the kernel (for `io_uring_probe`,
   the offset of its op array), and the offsets of the SQE fields and of
   selected fields of the others (decisions/io-uring-baseline).
2. **One check at init, then no probing and no fallback.** Init requires
   every feature bit in `REQUIRED_FEATURES` and every opcode in
   `required_opcodes`, and refuses a kernel that lacks one with `-ENOSYS`.
   No later path tests the kernel's version or features. Those checks
   stop at what Linux 6.15 has (open/uring-baseline-unchecked-features).
3. **The ring's memory is the kernel's.** The SQ and CQ rings and the SQE
   array are mapped from the ring descriptor and unmapped before it is
   closed. The caller's region holds executor state and tables only
   (decisions/ring-memory-is-the-kernels).
4. **Ring words are shared-memory atomics.** The kernel's SQ head and CQ
   tail are read with acquire loads where they guard entries: a free SQ
   slot, a posted CQE. Its SQ flags are a relaxed hint, read after a full
   fence where `SQPOLL`'s `NEED_WAKEUP` must not be missed. The words this
   side writes (SQ tail, CQ head, a buffer ring's tail) are published with
   release stores, after the entries they cover are written.
5. **Every record ends in completions the contract counts.** A record the
   translation rejects still takes its place in the SQ, as a NOP that
   completes with the errno (`IORING_NOP_INJECT_RESULT`). It keeps the
   record's `user_data` and `LINK` flag, so it fails its chain like a
   kernel failure. It completes once, with `MORE` clear and no `NOTIF`
   (decisions/zero-copy-completion-count). A record a refused call did
   not take (`*taken`) has no effect and no completion.
6. **A chain never spans batches.** The last record of a batch is submitted
   without `IOSQE_IO_LINK`, as is one before a `GETDENTS`. A chain is
   placed in the SQ whole, after a flush if needed, so a refused call's
   `*taken` never ends inside one; a chain longer than the whole SQ fails,
   each record alone with `-EINVAL`.
7. **The contract's registration errors are the executor's own.** `-EBUSY`,
   `-EEXIST`, `-ENOENT` and the table-bounds `-EINVAL` are decided before
   any kernel call, so both executors give them alike.
8. **The CQ outsizes the SQ.** Init requires `cq_entries >= 2 *
   sq_entries`, and `submit_and_wait` refuses a `want` above the ring's CQ
   size with `-EINVAL` (decisions/executor-review-rules).
9. **Wake completions never reach `reap`.** They carry the reserved
   `user_data` `UINT64_MAX`, which no record may carry.
10. **Only a programming error is sticky.** A ring error of the
    programming class (decisions/errno-classes) is fatal: once
    `submit_and_wait` or `reap` has met one, every later `submit_and_wait`
    returns it, and `reap` makes no more enter calls but still copies what
    the CQ holds. A shortage or environment errno is returned once, with the
    records taken, and the next call tries again; only a batch that
    outsizes the SQ can make one fatal ("Failure handling"). The
    registration calls do not consult it.

## How it works

### Platform baseline

The baseline is Linux 6.18 (decisions/io-uring-baseline). Init checks the
kernel once (invariant 2). The required feature bits are `SINGLE_MMAP`
(one mapping holds both rings), `NODROP` (a full CQ overflows into a list
instead of dropping), `EXT_ARG` and `MIN_TIMEOUT` (the wait argument with a
timeout and a minimum wait), `REG_REG_RING` (register calls through the
registered ring), `RSRC_TAGS` (the tagged table updates), `CQE_SKIP`
(`SKIP_SUCCESS`) and `LINKED_FILE` (a `DIRECT` slot opened earlier in a
chain). The required opcodes are every one the translation emits, the wake
poll's `POLL_ADD` included.

When `io_uring_setup` itself fails with `-EINVAL`, the cause is either bad
options or a kernel that does not know a setup flag. Every kernel before
6.6 refuses `NO_SQARRAY` that way. `classify_refusal` then creates a plain
one-entry ring and returns `-ENOSYS` when its feature bits lack a required
one, else `-EINVAL`. `-ENOSYS` and `-EPERM` from setup (no io_uring, or
io_uring disabled for the caller) pass through unchanged.

The design relies directly on these kernel features: multishot receive,
provided-buffer rings with incremental consumption, zero-copy send
from registered buffers, vectored fixed-buffer disk reads and writes, the
extended wait argument with a minimum wait, bind and listen as ring
operations, direct descriptors and peek receives. It also uses vectored
sends (`IORING_SEND_VECTORIZED`), injected NOP results
(`IORING_NOP_INJECT_RESULT`), the socket command for socket options, the
buffer-ring status query (`IORING_REGISTER_PBUF_STATUS`), synchronous
cancel (`IORING_REGISTER_SYNC_CANCEL`) and NAPI registration with a
tracking mode. Init checks opcodes and feature bits only, not the SQE
flags and register calls among these
(open/uring-baseline-unchecked-features). Registered wait regions are not
used: the wait argument is a stack structure per call. Zero-copy
receive is not used (open/uring-zero-copy-receive), nor are splice and
pipes (decisions/no-splice).

`SEND_ZC` accepts `IORING_SEND_VECTORIZED` together with
`IORING_RECVSEND_FIXED_BUF` only from Linux 7.x. A vectored zero-copy send
from a registered region is therefore `SENDMSG_ZC` with `FIXED_BUF` and a
`struct msghdr` naming the vectors, supported since 6.15, on every kernel
(decisions/io-uring-baseline).

### The vendored headers

`src/io/uapi/io_uring.h` and `src/io/uapi/io_uring/zcrx.h` are the
kernel's UAPI headers of Linux 7.2.6, as `make headers_install` installs
them. [`src/io/uapi/README.md`](../../../src/io/uapi/README.md) gives their
origin, checksums, licence, local changes and refresh procedure. The
copies declare every opcode, flag and structure the executor uses,
whatever the build machine's `linux-libc-dev`. The one local change that
matters: `io_uring.h` includes `"io_uring/zcrx.h"`, the copy beside it,
so no system io_uring header is read. `src/io/uring.h` defines
`__DECLARE_FLEX_ARRAY` when the system's `<linux/stddef.h>` predates it
(Linux 5.16), and includes the header with `-Wpedantic` silenced, because
the header uses an empty struct and an enumerator above `INT_MAX`.

A refreshed header must keep every layout `uring.c` asserts (invariant 1).
`zcrx.h` is there because `io_uring.h` includes it; the executor uses
nothing from it.

### Application-owned ring

`vsr_io_ring_layout` sizes the translation tables from the supplied entry
counts, with no minimum CQ:SQ ratio or rounding. Counts are bounded as below;
both queues must be nonempty. The storage needs `max_align_t` alignment,
not page alignment. `vsr_io_ring_init` binds the tables to caller memory and
borrows the caller's mapped SQE array, fd and sparse tables without a system
call. It does not set up or check the ring or register the sparse tables.
`vsr_io_ring_registrar` supplies only `random`, `update_buffer` and
`buffer_ring`; its registration calls use the ordinary ring fd.
The caller advances both queues, submits, waits and handles its own CQEs.
The ring and batch requirements are in `include/vsr-io.h`.

The owning executor embeds the same table state but uses the registered ring
index for its calls. The kit carries no queue cursors, wake state or driver
failure state.

### Layout and init

`vsr_io_uring_layout` sums `sizeof(struct vsr_io_uring)` and its tables:

- the registered regions, `buffer_regions` entries, for `FIXED_BUFFER`
  checks;
- the buffer-ring groups, at most `VSR_IO_URING_GROUPS` (8);
- the pending `DIRECT` records that name a slot, `cq_entries` entries;
- one `struct __kernel_timespec` and one `struct msghdr` per SQ ring entry.

The region's alignment is the page size. `sq_entries` above 32768,
`cq_entries` above 65536, `file_slots` above 2^20 or `buffer_regions` above
2^14 are `VSR_ELIMIT`; a zero `sq_entries`, a nonzero `reserved` or
`cq_entries < 2 * sq_entries` are `VSR_EINVAL`. `vsr_io_uring_init`
answers each of these, and a region that is not page-aligned or is too
small, with `-EINVAL`.

Init then:

1. creates the ring with `SINGLE_ISSUER | SUBMIT_ALL | NO_SQARRAY |
   CQSIZE`, plus `DEFER_TASKRUN | COOP_TASKRUN | TASKRUN_FLAG`, or, when
   `sqpoll_idle_ms > 0`, `SQPOLL` in their place (the kernel refuses the
   task-work flags with it), with `SQ_AFF` when `sqpoll_cpu` is not
   `UINT32_MAX`;
2. checks the feature bits;
3. maps both rings in one mapping at `IORING_OFF_SQ_RING` and the SQEs at
   `IORING_OFF_SQES`, and resolves the ring words from the offsets setup
   returned. The kernel rounds both ring sizes up to powers of two; ring
   sizes other than the rounded options, or ring-word offsets outside the
   mapping, are `-EINVAL`. With `NO_SQARRAY` there is no index array: ring
   index `i` is `sqes[i & mask]`;
4. registers the ring descriptor (`IORING_REGISTER_RING_FDS`); every later
   enter and register call goes through the registered index.
   `REGISTERED_FD_ONLY` is not used, because `vsr_io_uring_fd` must return
   a real descriptor for callers that poll the ring from epoll;
5. probes the opcode table (`IORING_REGISTER_PROBE`);
6. registers NAPI busy polling when `napi_busy_poll_us > 0`
   (`IO_URING_NAPI_REGISTER_OP` with dynamic tracking: the ring learns the
   NAPI ids of the sockets it polls);
7. creates the wake eventfd and submits its multishot poll.

A failure at any step closes what was opened, as deinit does, and returns
the errno.

### Translation

`vsr_io_uring_translate` fills one zeroed SQE from one record. Flags map
one to one: `LINK` to `IOSQE_IO_LINK`, `FIXED_FILE` to `IOSQE_FIXED_FILE`
(`CLOSE` and `CANCEL` carry the slot in their own fields instead),
`BUFFER_SELECT` to `IOSQE_BUFFER_SELECT`, `SKIP_SUCCESS` to
`IOSQE_CQE_SKIP_SUCCESS`, `DIRECT` to `file_index` (the slot plus one, or
`IORING_FILE_INDEX_ALLOC`), `FIXED_BUFFER` to the `*_FIXED` opcode or
`IORING_RECVSEND_FIXED_BUF` with `buf_index`. `vsr_io_uring_reap_one`
maps the CQE flags back: `F_MORE`, `F_BUFFER` with the buffer id in the
upper bits, `F_BUF_MORE`, `F_NOTIF`.

The translation also supplies what the contract needs and the SQE fields
do not give:

- **`FIXED_BUFFER` ranges.** Every `addr`/`length`, or every vector, must
  lie inside region `buffer_index`, else `-EFAULT`. The kernel would refuse
  it too; checking first makes the failure deterministic and the same as
  the simulation's. Zero-copy sends are the exception: their range check
  is the kernel's, because only a kernel failure is followed by the
  `NOTIF` the contract promises. Plain `RECV` and `SEND` have no
  fixed-buffer form in the kernel, so after the check the flag is dropped.
- **Flag scope.** `FIXED_BUFFER`, `BUFFER_SELECT` and `DIRECT` on an
  opcode that does not take them, an unknown record flag, an `op_flags`
  bit unknown to an opcode with its own flags (RECV, SEND, ACCEPT, FSYNC,
  TIMEOUT, TIMEOUT_UPDATE, CANCEL), or more than 1024 vectors
  (`UIO_MAXIOV`), are `-EINVAL`.
- **Shapes.** Also `-EINVAL`: `FIXED_BUFFER` with `BUFFER_SELECT`; a
  multishot receive without `BUFFER_SELECT`; `SKIP_SUCCESS` on a multishot
  receive or accept or a zero-copy send; a multishot `DIRECT` accept that
  names its slot; a negative `fd2` under `DIRECT` other than
  `VSR_IO_SLOT_ALLOC`; a `TIMEOUT_UPDATE` with `addr2` NULL; a `length`
  above `INT_MAX` on SOCKET, LISTEN, SHUTDOWN and the socket options, or an
  `offset` above it on SOCKET. A `CLOSE` with `FIXED_FILE` and a negative
  slot is `-EBADF`.
- **Sends.** `SEND` always carries `MSG_NOSIGNAL`. `SEND` and a
  non-selecting `RECV` carry `MSG_WAITALL` under `LINK`, so a short
  transfer fails the chain. Zero-copy sends are `SEND_ZC`, or `SENDMSG_ZC`
  when vectored from a registered region.
- **Per-slot tables.** The kernel reads the timespec of a `TIMEOUT` or a
  `TIMEOUT_UPDATE` and a `SENDMSG_ZC`'s `msghdr` when it consumes the SQE,
  not when it is written. Both live in tables indexed like the SQ ring.
- **Direct slots.** A `DIRECT` record that names its slot completes with 0
  in the kernel. The executor remembers its `user_data` and slot until the
  completion and reports the slot as the result. A full table
  (`cq_entries` entries) makes the record fail with `-EAGAIN`. A
  `SKIP_SUCCESS` record is not remembered: its success posts nothing.
- **Receives.** A `BUFFER_SELECT` receive carries
  `IORING_RECVSEND_POLL_FIRST`, so the kernel selects the buffer at a
  delivery and an empty ring is `-ENOBUFS` then, never at arming
  (decisions/executor-conformance-cases).
- **Options and opens.** `GETSOCKOPT` at a level other than `SOL_SOCKET`
  is refused with `-EOPNOTSUPP`, the only level the kernel's socket command
  serves. A `DIRECT` `OPENAT` strips `O_CLOEXEC`, and a non-direct `ACCEPT`
  sets `SOCK_CLOEXEC` (decisions/executor-review-rules).
- **`PROVIDE`** in the owning executor takes no SQ slot on success:
  `submit_and_wait` runs it (see the contract). One that reaches translation,
  because it carries a flag or follows a `LINK` record, is `-EINVAL`.
  `GETDENTS` has no kernel opcode: the executor makes its system calls, or
  refuses it, and uses an SQ slot for a NOP with the result. It splits a
  chain: the records around it run.

### Submitting and waiting

`submit_and_wait` sets `*taken` to 0 and returns a sticky failure first
(invariant 10). It refuses a batch holding `user_data` `UINT64_MAX`, or a
`want` above the CQ size, with `-EINVAL` before writing anything. Then it:

1. re-arms the wake poll if its multishot ended;
2. makes room in the SQ for a NOP per valid `PROVIDE` record, in case it
   fails, and for the batch's first chain, at most the whole SQ: a call
   that runs its `PROVIDE` records thus takes at least that chain;
3. runs every valid `PROVIDE` record of the batch, so a receive armed in
   the same batch takes the buffers; a failed one gets an injected NOP;
4. writes the other records chain by chain (invariants 5 and 6), running
   each `GETDENTS` as it comes to it, and counts each placed chain in
   `*taken`. When the SQ cannot take the next chain, it flushes with an
   enter; under `SQPOLL` it waits for the SQ thread with
   `IORING_ENTER_SQ_WAIT`, entering again on `-EINTR`. A flush or wait
   that fails with a shortage or environment errno, or a flush that leaves
   the SQ short without `SQPOLL` (`-EBUSY`), ends the call with that
   errno: the records placed stay in the SQ and are taken, and the next
   call's enter submits them;
5. publishes the tail and enters once with `GETEVENTS` and no minimum,
   so deferred task work runs and completions already due are posted.
   Under `SQPOLL` the SQ thread takes the SQEs; the enter wakes it only
   when it sleeps (`SQ_WAKEUP`, checked after a full fence). `-EINTR`
   enters again, and `-EAGAIN` and `-EBUSY` go on to the waits;
6. loops: it returns 0 when a wake completion is in the CQ, when `want`
   completions are, when the deadline has passed, or when `min_wait_ns`
   has elapsed since the call and one completion exists. Otherwise it
   enters with `GETEVENTS | EXT_ARG` and a `struct io_uring_getevents_arg`
   on the stack, holding the relative timeout to the deadline.

Inside the batching window (`min_wait_ns`) the wait asks for `want`
completions. With a deadline past the window, it sets `min_wait_usec` to
the window's end, so the kernel returns there once one completion exists.
With no deadline, the window's end is the timeout instead, since the
kernel's minimum alone would act as one; with a deadline inside the
window, the deadline is the timeout. Outside a window, each wait asks for
one completion more than are present, so a wake (a single completion)
always ends it. `-ETIME` and `-EINTR` loop. `-EAGAIN` and `-EBUSY` return
0, because completions must be reaped first. Any other errno of step 5 or
a wait is returned with every record taken (invariant 10).

### Reaping

`reap` first enters with `GETEVENTS` and no minimum when the SQ flags carry
`IORING_SQ_TASKRUN` or `IORING_SQ_CQ_OVERFLOW`, so deferred task work and
overflowed completions are posted without blocking. A programming errno of
that enter is kept (invariant 10); any other is ignored. It then copies the
CQEs between head and tail, up to `capacity`, and advances the head once.
A wake completion is consumed on the way: the eventfd is read to reset it,
and a wake poll whose multishot ended is re-armed by the next
`submit_and_wait`.

### Registration

- `register_files`: `IORING_REGISTER_FILES2`, sparse. The kernel refuses a
  table larger than `RLIMIT_NOFILE` with `-EMFILE`; the executor then
  raises the process's soft limit by the table's size, within the hard
  limit, and retries once. The raised limit stays.
- `update_file`: `IORING_REGISTER_FILES_UPDATE` of one slot; a result
  other than one slot updated is `-EINVAL`. The table holds its own
  reference, so the executor closes the caller's descriptor once it is
  installed.
- `register_buffers` and `update_buffer`: `IORING_REGISTER_BUFFERS2`,
  sparse, and `IORING_REGISTER_BUFFERS_UPDATE` with a zero tag. The
  executor keeps each region for the `FIXED_BUFFER` checks.
- `buffer_ring`: `IORING_REGISTER_PBUF_RING` over the caller's memory,
  zeroed first, with `IOU_PBUF_RING_INC` for `INCREMENTAL`;
  `IORING_UNREGISTER_PBUF_RING` for `entries == 0`.
- `provide`: writes `struct io_uring_buf` entries, then publishes the
  16-bit tail, which overlays entry 0, with a release store. Before
  answering `-ENOSPC` it reads the kernel's head
  (`IORING_REGISTER_PBUF_STATUS`, decisions/provided-ring-head). This register
  call waits for neither disk nor network. Only a query advances the cached
  head, so expect one about once per ring's worth of buffers provided in
  normal operation. A failed query returns its negative errno.

### Clock, entropy and wake

`now` is `CLOCK_MONOTONIC`, kept below `VSR_NO_DEADLINE`, and 0 if
`clock_gettime` fails. `random` is
`getrandom(2)`. `wake` writes 1 to the eventfd, from any thread; the
ring's multishot `POLL_ADD` on it posts the completion that ends a wait.
The write's `EAGAIN` is ignored: a saturated counter means a wake is
already pending.

### Deinit

`vsr_io_uring_deinit` drains, then closes:

1. It cancels every request in flight, in rounds:
   `IORING_REGISTER_SYNC_CANCEL` with `ANY | ALL` and a 10 ms timeout,
   then an enter with `GETEVENTS` that posts the cancelled completions,
   which are discarded. Rounds go on while the cancel finds requests or
   reports them still completing, for at most one second. Under `SQPOLL`
   it then waits up to 10 ms more for the SQ thread's completions.
2. It unregisters the ring descriptor and unmaps both mappings.
3. It closes the ring, which releases every registration, and the eventfd.

The kernel finishes a closed ring asynchronously and still writes its ring
words then, which is why the mappings are the kernel's (invariant 3). The
drain bounds what can still complete into the caller's buffers during that
teardown. A request the cancel cannot reach (a zero-copy send awaiting its
`NOTIF`, an operation in progress in a kernel worker) still completes
then, so the caller must see such records complete before deinit.

### The executor contract

Both executors implement exactly this. Every result is the operation's
result or a negative errno. Completions of independent records may be
reaped in any order. `user_data` is returned unchanged. Unless stated, a
record produces exactly one completion. Where a flag is named after an
io_uring flag, its semantics are io_uring's. The cases the kernel decides
were settled by the conformance suite
(decisions/executor-contract-conformance,
decisions/executor-close-and-unregister,
decisions/executor-conformance-cases, decisions/executor-review-rules,
decisions/zero-copy-completion-count).

Record flags:

| Flag | Meaning |
| --- | --- |
| `LINK` | The next record of the same `submit_and_wait` batch runs after this one succeeds. Success for READ, READV, WRITE, WRITEV, SEND and a non-multishot RECV is a result equal to the requested length, for every other opcode a non-negative result. On failure every remaining record of the chain completes `-ECANCELED`. A chain never spans batches |
| `FIXED_FILE` | `fd` is a slot of the registered file table; an empty slot completes `-EBADF` |
| `FIXED_BUFFER` | For READ, WRITE, READV, WRITEV, SEND and a non-selecting RECV: the memory (`addr`..`addr + length`, or every vector) lies in registered region `buffer_index`. Outside it, or an unregistered index: `-EFAULT` |
| `BUFFER_SELECT` | RECV takes buffers from ring `buffer_group` |
| `SKIP_SUCCESS` | No completion for a non-negative result; a failure still completes. On a multishot or zero-copy record: `-EINVAL` |
| `DIRECT` | OPENAT, SOCKET and ACCEPT: the descriptor goes to slot `fd2`, or a free slot when `fd2 == VSR_IO_SLOT_ALLOC`; the result is the slot; no free slot: `-ENFILE`. A multishot ACCEPT takes `VSR_IO_SLOT_ALLOC` only (`-EINVAL`) |

Opcodes:

| Opcode | Semantics |
| --- | --- |
| NOP | result 0 |
| READ, WRITE | `length` bytes at `offset` of `fd`, from or to `addr`; result the byte count, possibly short; past-end reads are short or 0. An `O_DIRECT` file requires `offset` and `length` aligned to the logical block (the device's on the ring, `options.block_bytes` in the simulation), else `-EINVAL`, and `addr` aligned to the device's DMA alignment, which the simulation does not check |
| READV, WRITEV | `addr` is `struct vsr_io_vec[length]`; same results |
| FSYNC | `DATASYNC` selects fdatasync; result 0. The simulation marks every block written before the record's submission as synced |
| FALLOCATE | zero-filled preallocation of `[offset, offset + length)`; `op_flags` is the mode, and only mode 0 is contract (the simulation refuses others with `-EINVAL`); `-ENOSPC` when the simulation's capacity is exceeded |
| OPENAT | `fd` a directory (`AT_FDCWD`, or `VSR_SIM_ROOT` for the node root), `addr` a NUL-terminated path, `op_flags` the `O_*` flags (`O_CLOEXEC` dropped under `DIRECT`), `length` the mode; result the descriptor or slot; `-ENOENT`, `-EEXIST` (with `O_EXCL`) as libc |
| CLOSE | `fd`, or the slot with `FIXED_FILE`, which becomes empty; result 0. It never completes the records pending on the descriptor: they keep the socket or file alive until they complete or are cancelled (the engine cancels, decisions/detach-and-close), and a socket's FIN goes out only then. A receive parked on a closed descriptor still delivers what the peer sends |
| RENAMEAT | `addr` to `addr2`, both relative to `fd`; atomic replace; result 0 |
| UNLINKAT | removes the name; open descriptors keep the data; result 0 or `-ENOENT` |
| MKDIRAT | `length` the mode; result 0 or `-EEXIST` |
| STATX | `addr` the path, `op_flags` the `AT_*` flags, `length` the `STATX_*` mask; fills `addr2` (`struct statx`); result 0. The simulation fills `stx_mask`, `stx_size`, `stx_blksize` and `stx_mode` only |
| SOCKET | `length` the domain, `op_flags` the type, `offset` the protocol: `AF_INET`, `AF_INET6` (ring only), `AF_UNIX`; result the descriptor or slot |
| CONNECT | to `addr` of `length` bytes; result 0, `-ECONNREFUSED` (no listener), `-EHOSTUNREACH` (simulation: partitioned, after `connect_timeout_ns`). A foreign family as the kernel orders it: an `AF_INET` socket answers `-EINVAL` below a `sockaddr_in`'s length, then `-EAFNOSUPPORT`; an `AF_UNIX` socket answers `-EINVAL`. BIND likewise |
| BIND | result 0 or `-EADDRINUSE` |
| LISTEN | `length` the backlog; result 0 |
| ACCEPT | With `MULTISHOT`: a completion per connection with `MORE` set, result the descriptor or slot. It ends with `MORE` clear on `-ECANCELED`, or on `-ENFILE` when `DIRECT` finds no free slot: that connection was accepted and is closed again, so its peer sees a reset, and later connections stay queued. Closing the listener does not end it: the listener lives until the record is cancelled. On the ring, a full CQ at a delivery also ends it, with that connection's result and `MORE` clear. Without `MULTISHOT`: one accept |
| RECV | Without `BUFFER_SELECT`: into `addr`/`length`; result the bytes, 0 at end of stream, `-ECONNRESET` on reset; `PEEK` returns bytes without consuming them. With `BUFFER_SELECT`: buffers come from ring `buffer_group` in the order provided; `BUFFER` is set and `buffer_id` names the buffer. Bytes land at the buffer's base plus what it already delivered (incremental rings) or at its base (other rings, which consume the whole buffer per completion). `BUFFER_MORE` set: the buffer stays at the ring's head and the next receive continues in it; clear: the buffer left the ring. With `MULTISHOT`, which requires `BUFFER_SELECT` (`-EINVAL`): a completion per delivery with `MORE` set. It ends with `MORE` clear on `-ENOBUFS` when the ring is empty or unregistered at a delivery (never at arming: the ring receives poll-first, the simulation parks the record until bytes arrive), on 0 at end of stream, on an error or cancel, or, on the ring, with that delivery's positive result when the CQ is full. An ended record must be resubmitted. A buffer is never in two receives at once |
| SEND | `addr`/`length`, or with `VECTORED` `addr` is `vsr_io_vec[length]`; result the bytes sent, possibly short (the caller resubmits the rest); `-EPIPE` or `-ECONNRESET` on a closed peer. With `ZERO_COPY`: two completions with the same `user_data`, first the result with `MORE` set, then one with `NOTIF` set and result 0 once the kernel no longer reads the buffers. Both arrive even after a failed send, such as an out-of-region `FIXED_BUFFER` (`-EFAULT`). The bytes stay unchanged until the `NOTIF`. A zero-copy record rejected before the kernel takes it (`SKIP_SUCCESS`, an unknown flag) completes once, `MORE` clear, so a first completion without `MORE` means no `NOTIF` follows. On an `AF_UNIX` socket a zero-copy send completes `-EOPNOTSUPP` with `MORE`, then its `NOTIF`, and sends nothing (decisions/send-flag-rule). Two sends on one socket may complete in either order |
| SHUTDOWN | `length` the `SHUT_*` how; result 0; the peer's receive returns 0 after the queued bytes |
| SETSOCKOPT, GETSOCKOPT | `op_flags = level << 16 \| name`, `addr`/`length` the value; result 0, or for GET the value's length. GETSOCKOPT serves `SOL_SOCKET` only; other levels complete `-EOPNOTSUPP`. The simulation serves `SO_KEEPALIVE` and `TCP_NODELAY` (`AF_INET` only) and answers other names `-ENOPROTOOPT` |
| TIMEOUT | fires at `offset` ns (absolute in the executor clock with `ABSOLUTE`, else relative to submission) with `-ETIME`; `-ECANCELED` when cancelled. The simulation adds its clock jitter fault |
| TIMEOUT_UPDATE | `addr2` points at the target's `user_data` (`uint64_t`), `offset` the new expiry, `ABSOLUTE` as for TIMEOUT; result 0 or `-ENOENT` |
| CANCEL | targets `offset` as `user_data`, or with `BY_FD` every record on `fd` (the object `fd` names now, as io_uring compares files; `-EBADF` when `fd` is closed). `ALL` cancels every match, else one, which one is unspecified. Result: the count with `ALL`, 0 when one was cancelled, `-ENOENT` when none matched, `-EALREADY` when the target is already completing. Cancelled records complete `-ECANCELED`; multishot ones end |
| FILES_UPDATE | io_uring's `FILES_UPDATE` (decisions/pure-engine-primitives): installs the `length` descriptors at `addr` (`int32_t`, `-1` empties a slot) into the registered slots from `offset`. Each slot takes its own reference; the descriptors stay open and the caller's, and are read when the record runs. Result: the count updated before the first failure, else `-EBADF` (a bad descriptor), `-EINVAL` (slots beyond the table or before registration, `length` 0, `FIXED_FILE`, `FIXED_BUFFER`, `BUFFER_SELECT` or `DIRECT`), `-EFAULT` (`addr` NULL). In a chain its success is a non-negative result |
| PROVIDE | The executor's own work, never a kernel operation: appends the `length` `vsr_io_buffer`s at `addr` to ring `buffer_group` as `provide` does, before any other record of the batch reaches the kernel, so a receive armed in the batch takes them. The array is read during the call. No completion on success; on failure one with `provide`'s errno. A flag, or a `LINK` record before it, is `-EINVAL`: it is never part of a chain |
| GETDENTS | Lists a directory (decisions/directory-listing). `fd` and `addr` name it as in OPENAT; `addr2` and `length` are a buffer aligned to 8 bytes; `offset` is 0, or the `position` of the last entry read. Fills the buffer with whole `struct vsr_io_dirent` entries, laid out as `getdents64(2)` writes them; result their bytes, 0 past the last entry, `-EINVAL` when the next one doesn't fit, else as OPENAT with `O_DIRECTORY`. `.` and `..` may be among them, the order is unspecified, and `type` may be `DT_UNKNOWN`. A read may stop before the buffer is full, after at least one entry: the kernel ends it early when the thread has a signal or task work pending. Only 0 says that the listing is over. While no name of the directory changes, reads from 0 to the end give each entry once. A flag, or a `LINK` record before it, is `-EINVAL`: it is never part of a chain. On the ring it blocks `submit_and_wait` while the directory is read |

Calls, all synchronous and executor-wide; only `wake` may come from
another thread:

| Call | Semantics |
| --- | --- |
| `register_files(slots)` | A sparse table of `slots` empty entries, once: a second call is `-EBUSY`; 0 slots, or more than the executor's limit, `-EINVAL` |
| `update_file(slot, fd)` | Installs `fd`, which the executor then owns; `CLOSE` with `FIXED_FILE`, or `update_file(slot, -1)`, closes it, though records pending on it keep the object as under CLOSE. `-EBADF` for a bad `fd`; `-EINVAL` for a slot outside the table or before registration. The engine installs through `FILES_UPDATE` records instead |
| `register_buffers(regions)` | A sparse table, once: a second call is `-EBUSY`; 0 regions, or more than the executor's limit, `-EINVAL` |
| `update_buffer(index, region)` | Installs or clears (`NULL`) a region; `-EINVAL` for an index outside the table or before registration. Replacing a region a pending record uses is a caller error: the simulation answers `-EBUSY`, the ring 0, and the kernel keeps the old registration alive until those records complete |
| `buffer_ring(group, entries, flags, memory)` | Registers ring `group` of `entries` (a power of two, at most 32768) over `memory`: page-aligned, at least `16 * entries` bytes, the caller's again once the ring is unregistered by `entries == 0`. `INCREMENTAL` selects incremental consumption. A registered group: `-EEXIST`; unregistering an unknown group: `-ENOENT`; bad arguments: `-EINVAL`. The ring holds 8 groups and refuses a ninth with `-ENOSPC`. Unregistering with receives pending is allowed: the buffers are the caller's at once, and each pending receive ends with `-ENOBUFS` at its next delivery |
| `provide(group, buffers, count)` | Appends buffers at the ring's tail; ids are the caller's, 16-bit. A full ring: `-ENOSPC`; an unknown group: `-ENOENT`. The engine provides through `PROVIDE` records; the call serves a caller's own rings |
| `submit_and_wait(sqes, count, taken, want, min_wait_ns, deadline_ns)` | Submits all `count` records, then waits as `include/vsr-io.h` states; `*taken` (`taken` may be NULL) is then `count`. Returns 0 on return by completions, deadline or wake: a timeout is a normal return, never `-ETIME`. Else a negative errno, without waiting, and `*taken` the records taken from the batch's start: they complete, the others had no effect. A chain is taken whole or not at all; every `PROVIDE` record has run when `*taken > 0`, none when it is 0. Only a programming errno is kept for later calls. A record whose `user_data` is `UINT64_MAX` makes it return `-EINVAL` before anything is submitted, `*taken` 0. On the ring, so does a `want` above the CQ size; the simulation's completion queue has no size, and the simulation takes a batch whole or refuses it |
| `reap(cqes, capacity)` | Moves up to `capacity` completions; never blocks |
| `now()` | Monotonic nanoseconds; the node clock in the simulation |
| `random(bytes, size)` | Fills `bytes` |
| `wake()` | Makes a blocked `submit_and_wait` return, or the next one if none is blocked. Idempotent. A `reap` that runs before that next wait consumes the pending wake, on both executors |

The suite runs one scenario per row, over the simulation (node 0 is the
executor, node 1 the peer) and over the ring (loopback sockets and a
temporary directory). It covers `FILES_UPDATE`'s references, partial
counts and refusals; `PROVIDE` taken by a receive in the same batch,
before or after it; `*taken` of a batch taken whole and of one refused;
every way a multishot record ends; incremental consumption with buffers
smaller than a delivery; `-ENOBUFS` and re-arming; both zero-copy
completions with and without `FIXED_BUFFER`; short sends into a full
socket buffer; LINK success and failure; each kind of CANCEL; `DIRECT`
allocation and exhaustion; directory listings; `O_DIRECT` alignment;
`FIXED_BUFFER` rejection; rename atomicity; timeouts, absolute and
relative, updated and cancelled; and a wake, from another thread on the
ring and from the same thread in the simulation.

## Edges

- **The engine** ([engine.md](engine.md)) is the executor's main caller.
  Its primitives make no executor call (decisions/pure-engine-primitives):
  its run-time registration is `FILES_UPDATE` and `PROVIDE` records, and
  its loop forms are the [overview](overview.md)'s.
- **The caller** chooses the options, supplies the page-aligned region
  `vsr_io_uring_layout` sizes, and may share the executor with the engine,
  routing completions by the owner tag in `user_data`'s top byte.
  `vsr_io_uring_fd` lets it poll the ring from epoll or another ring.
- **The simulation** ([sim.md](../sim.md)) implements the same contract.
  Where Linux and the simulation answer differently within it, see
  open/sim-kernel-divergence.
- **Links** choose each send's flags (decisions/send-flag-rule), and so
  whether a send is zero-copy and fixed-buffer.
- **The kernel** decides what the contract leaves open: short counts,
  which record a CANCEL without `ALL` takes, and the timing of
  `-EALREADY`.

## Failure handling

- **Init** refuses, with nothing left open: `-EINVAL` for a bad region or
  options, or options the kernel refuses; `-ENOSYS` for a kernel without
  io_uring or lacking a feature init's checks cover
  (open/uring-baseline-unchecked-features); `-EPERM` when io_uring is
  disabled for the caller; any other errno of setup, mapping, registration
  or the eventfd as it came.
- **A record's failure** is its completion's result. A record the
  translation rejects completes through an injected NOP in its place
  (invariant 5). `PROVIDE` failures and `GETDENTS` results complete the same
  way, unchained.
- **A ring error** in `submit_and_wait` ends the call, without waiting.
  A shortage or environment errno (decisions/errno-classes) is returned
  once: from a mid-batch flush or SQ wait, or a flush that leaves the SQ
  short without `SQPOLL` (`-EBUSY`), with `*taken` the records placed so
  far; from the batch's last enter or a wait, with every record taken.
  There `-EINTR` and `-ETIME` loop and `-EAGAIN` and `-EBUSY` return 0. A
  programming errno is fatal and kept for every later call (invariant
  10). So is any errno that would leave `*taken` inside a chain longer
  than the SQ, or at 0 after `PROVIDE` records ran because the room for
  their NOPs and the first chain was more than the SQ: only a batch that
  outsizes the SQ meets those. In `reap`, an enter's programming errno is
  kept and any other ignored. `vsr_io_run` keeps the records not taken
  and offers them again after its backoff, and stops on a programming
  errno ([engine.md](engine.md), "The loop").
- **Registration calls** return their errno and leave the executor's
  tables unchanged on failure.
- **`random`** aborts the process when `getrandom` fails with anything but
  `EINTR`: there is no sound value to return.
- **Deinit** cannot fail. Its drain gives up after one second; what is
  still in flight then completes during the kernel's teardown.

## Tests

- `tests/unit/uring_translate` translates records into SQEs in test memory,
  with no ring: every opcode and flag combination, the `FIXED_BUFFER`
  region checks, the per-slot tables and the CQE flags. It also checks the
  borrowed kit's layout, initialization and registrar.
- `tests/integration/uring_smoke` runs every opcode and flag against the
  kernel, through the public API, over four rings: default, `SQPOLL`
  (10 ms idle), NAPI (20 us busy poll) and both. A variant the machine
  refuses with `EPERM` is reported and skipped. It also covers a full SQ
  mid-batch with chains, the wake from another thread, and what each
  variant changes, such as reading back the NAPI registration.
- `tests/integration/uring_refusals` emulates older kernels under a
  seccomp filter (Linux 6.1, 6.11, 6.14, and one without networking). Each
  must be refused with `-ENOSYS` with every descriptor closed, while a real
  refusal of the options stays `-EINVAL`. Under another filter, a
  supervisor thread fails a working ring's enters by kind: a mid-batch
  flush, a batch's last enter, a wait and `reap`'s. It checks `*taken`,
  which errnos are kept, that the records placed are submitted by the next
  call, and that a call that took nothing ran no `PROVIDE`, on a ring
  without `SQPOLL`; a failing `SQ_WAIT` is not tested.
- `tests/integration/executor_conformance` runs the contract over the
  simulation and three ring columns, `uring`, `uring-sqpoll` and
  `uring-napi`, and through the fault-injecting wrapper at rate zero over
  each executor; over the wrapper alone, `faulty_rates` turns every fault
  on and checks each kind was injected and every byte still arrived.
  Loopback sockets carry no NAPI id, so the NAPI runs cover
  the registration and every path with busy polling on, not the polling of
  a device queue.

## Known limits

- NAPI busy polling is never tested against a device queue
  (open/test-uring-napi-device).
- Some conformance rows skip over the ring, two of them on every runner
  (open/test-ring-conformance-skips).
- Under `SQPOLL`, deinit's drain does not wait for SQEs the SQ thread has
  not consumed (open/uring-sqpoll-deinit-drain).
- There is no `MSG_RING` record for cross-engine completions
  (open/uring-msg-ring; decisions/cross-engine-wakeup), no zero-copy
  receive (open/uring-zero-copy-receive), and no store-only IOPOLL
  executor (open/uring-store-iopoll).
- The contract leaves some record shapes open, and the two executors
  answer them differently (open/executor-unsettled-shapes).
- The ring holds at most 8 buffer-ring groups (`VSR_IO_URING_GROUPS`).
- Init admits kernels from 6.15 that pass its checks but lack a feature
  the executor uses (open/uring-baseline-unchecked-features).
- A `FILES_UPDATE` whose `offset + length` wraps 64 bits escapes the
  table check (open/uring-files-update-offset-wrap).
- A batch that outsizes the SQ (a chain longer than it, or `PROVIDE`
  records that leave no room for the first chain) makes a flush's
  shortage errno fatal ("Failure handling").
