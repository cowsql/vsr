# Borrowed-ring translation and the Linux test executor

Covers: `src/io/uring.c`, `src/io/uring.h`, `src/io/uapi/io_uring.h`, `src/io/uapi/io_uring/zcrx.h`, `src/io/uapi/README.md`
Contract: `include/vsr-io.h` (records, kit and registrar); `include/vsr-sim.h` (test executor); `docs/development.md` (kernel baseline)
Tests: `tests/unit/uring_translate.c`, `tests/integration/uring_smoke.c`, `tests/integration/uring_shared.c`, `tests/integration/uring_refusals.c`, `tests/integration/executor_conformance.c`

## Purpose

Submission and completion records are the seam between the engine and its
host (decisions/executor-is-the-seam). On Linux the application owns its
ring and uses `vsr_io_ring_*` to translate records and register buffers.
The [engine](engine.md) builds the submission records and consumes the
completions. The Linux driver in `tests/lib/uring_executor` and the
[simulation](../sim.md) implement the `vsr-sim.h` executor interface so the
same test workloads run over both. The Linux test driver is not part of
`libvsr.a`, and the engine does not use this interface.

## Invariants

1. **libc alone.** The kit registers resources with `io_uring_register`
   through `syscall(2)`. The test driver also calls `io_uring_setup` and
   `io_uring_enter`. Both use the vendored UAPI. Static assertions pin the
   sizes and offsets each exchanges with the kernel (decisions/io-uring-baseline).
2. **No probing or fallback.** The kit's layout and init do not inspect or
   interact with the ring. Linux 6.18 and the ring requirements in
   `include/vsr-io.h` are the application's responsibility.
3. **The kit borrows; the application owns.** Caller storage holds kit
   tables, not SQ or CQ mappings. The kit never creates, submits to, waits
   on, reaps or closes a ring. The application keeps the fd, mappings and
   tables live until the kit and engine are done, and sees all outstanding
   work complete or cancelled and reaped before reusing memory the ring
   can still access. Closing the ring is asynchronous, not a drain.
4. **Ring words are shared-memory atomics.** The test driver acquires the
   kernel's SQ head and CQ tail before reusing slots or reading CQEs. It
   checks `NEED_WAKEUP` after a full fence. The driver publishes SQ tail
   and CQ head, and the kit publishes provided-buffer tail, with release
   stores after accessing the entries they cover.
5. **One failed record preserves its place.** Prep replaces a rejected
   record by an injected NOP, keeping `user_data` and `LINK`. The failure
   CQE has neither `MORE` nor `NOTIF` (decisions/zero-copy-completion-count).
6. **A chain is published whole and never spans batches.** The application
   reserves room before preparing a whole batch; SQPOLL must see the whole
   chain at tail publication. The test driver clears the last `LINK` in a
   batch and any one before a `GETDENTS`; a chain longer than the entire SQ
   fails as individual `-EINVAL` records. On non-SQPOLL rings a short enter
   ending at a chain boundary leaves work for another enter. If the last
   SQE consumed still links to an unconsumed entry, never submit the
   severed suffix as it stands. Both kv and the test driver stop with
   `-EIO`; they do not infer that the ring's memory targets are now safe.
7. **Registration errors agree where the contract requires.** Duplicates,
   unknown groups and invalid table indexes are checked before the kernel
   call. Replacing a region still in use is a caller error.
8. **The test driver's CQ outsizes its SQ.** `uring_executor_init` requires
   `cq_entries >= 2 * sq_entries`; its waits refuse `want` beyond the CQ
   size. The kit imposes no such ratio (decisions/executor-review-rules).
9. **Test driver wake CQEs never reach `reap`.** Their `user_data` is
   `UINT64_MAX`, reserved by the executor interface, not by kit translation.
10. **The test driver keeps fatal errors.** An enter's programming errno,
    a split chain or a refusal that cannot preserve batch accounting is
    sticky. Later `submit_and_wait` calls return it without submitting;
    `reap` copies CQEs already posted without entering. Registration calls
    do not consult it.

## How it works

### Platform baseline

[The platform and headers](uring-platform.md) describes the Linux baseline,
what the kit and test driver each use, and their vendored UAPI.

### Application-owned ring

`vsr_io_ring_layout` sizes the translation tables from the supplied entry
counts, with no minimum CQ:SQ ratio or rounding. Both queues must be
nonempty. The SQ is bounded at 32768, the CQ at 65536, the file table at
2^20 entries and the buffer table at 2^14. Storage needs `max_align_t`
alignment and holds:

- the fixed-buffer regions, `buffer_regions` entries;
- at most eight provided-buffer groups;
- the named `DIRECT` records awaiting a CQE, `cq_entries` entries;
- one timeout timespec and one `msghdr` per SQ entry.

`vsr_io_ring_init` binds the tables to caller memory and borrows the mapped
SQE array, ordinary fd and sparse tables without a system call.
`vsr_io_ring_registrar` returns a `struct vsr_io_registrar` packaging
`update_buffer` and `buffer_ring` with the kit as context. These synchronous
calls return 0 or a negative errno and use the ordinary ring fd. The engine
calls them only at init, attach, detach and deinit; the registrar and its
context must stay valid through deinit. The application fills the engine
seed separately. The kit has no queue cursors, wake state or driver failure
state.

The caller advances both queues, submits, waits and handles its own CQEs.
`vsr_io_ring_prep` fills exactly one free, final mapped SQE without reserving
room or publishing the SQ. The caller publishes each batch in order as a
unit, with its chains already delimited. `vsr_io_ring_cqe` converts one kit
completion without advancing the CQ. Convert each only once: a named
`DIRECT` completion releases its tracking entry. Its `user_data` must be
unique among outstanding kit records if tracked. The full ring and batch
requirements are in `include/vsr-io.h`. In particular `DEFER_TASKRUN` does
not reliably wake an external poll (epoll or another ring), so omit it when
waiting elsewhere. kv treats a split as fatal and exits rather than
retrying the suffix or freeing potentially live buffers.

### Test driver layout and init

`uring_executor_layout` sizes the driver and its kit, rounding SQ and CQ
counts up to powers of two to match the kernel. Storage is page-aligned.
The options share the kit's maxima and also reject a nonzero `reserved`
or a CQ smaller than twice the SQ. `uring_executor_init` answers invalid
options or storage with `-EINVAL`.

The driver creates a ring with `SINGLE_ISSUER | SUBMIT_ALL | NO_SQARRAY |
CQSIZE`, adding `DEFER_TASKRUN | COOP_TASKRUN | TASKRUN_FLAG` by default, or
`SQPOLL` in their place (and `SQ_AFF` for a pinned CPU). It maps both rings
at `IORING_OFF_SQ_RING` and the SQEs at `IORING_OFF_SQES`. It registers the
ring descriptor for its enters and registration calls, but passes the
ordinary descriptor to the kit. The driver optionally registers NAPI busy
polling with dynamic tracking, then creates the wake eventfd and submits
its multishot poll. A failing init closes what it opened and returns the
errno. It does not probe for old kernels.

### Translation

`vsr_io_ring_prep` fills one zeroed SQE from one record. Flags map
one to one: `LINK` to `IOSQE_IO_LINK`, `FIXED_FILE` to `IOSQE_FIXED_FILE`
(`CLOSE` and `CANCEL` carry the slot in their own fields instead),
`BUFFER_SELECT` to `IOSQE_BUFFER_SELECT`, `SKIP_SUCCESS` to
`IOSQE_CQE_SKIP_SUCCESS`, `DIRECT` to `file_index` (the slot plus one, or
`IORING_FILE_INDEX_ALLOC`), `FIXED_BUFFER` to the `*_FIXED` opcode or
`IORING_RECVSEND_FIXED_BUF` with `buf_index`. `vsr_io_ring_cqe`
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
  in the kernel. The kit remembers its `user_data` and slot until the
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
- **Standalone work.** `PROVIDE` and `GETDENTS` must have no flags and
  must not follow a `LINK` record. Prep sees only one record, so it checks
  the flags; the caller checks chain placement. Prep runs `PROVIDE` before
  SQ publication using the checked `provide` path under Registration. It
  leaves a NOP carrying the result, with `IOSQE_CQE_SKIP_SUCCESS` only on
  success. `GETDENTS` has no kernel opcode. Prep blocks for the directory
  read and leaves a NOP carrying the result. Stores list only while opening.
  These are the only two kinds of records that can make system calls in prep.

### Submitting and waiting in the test driver

`submit_and_wait` sets `*taken` to 0 and returns a sticky failure first
(invariant 10). It refuses a batch holding `user_data` `UINT64_MAX`, or a
`want` above the CQ size, with `-EINVAL` before writing anything. Then it:

1. re-arms the wake poll if its multishot ended;
2. makes room in the SQ for a NOP per valid `PROVIDE` record, in case it
   fails, and for the batch's first chain, at most the whole SQ: a call
   that runs its `PROVIDE` records thus takes at least that chain;
3. runs every valid `PROVIDE` record of the batch, so a receive armed in
   the same batch takes the buffers; a failed one gets an injected NOP and
   a successful one uses no SQ slot;
4. uses `vsr_io_ring_prep` for ordinary records and standalone `GETDENTS`,
   writing chain by chain (invariants 5 and 6). It rejects `PROVIDE` and
   `GETDENTS` with flags or that follow a `LINK`, without doing their work.
   It counts each placed chain in `*taken`. When the SQ cannot take the next
   chain, it flushes with an
   enter; under `SQPOLL` it waits for the SQ thread with
   `IORING_ENTER_SQ_WAIT`, entering again on `-EINTR`. A flush or wait
   that fails with a shortage or environment errno, or a flush that leaves
   the SQ short without `SQPOLL` (`-EBUSY`), ends the call with that
   errno: the records placed stay taken. A later call can drive SQ entries
   left at a chain boundary without the caller offering those records again;
5. publishes the tail and enters with `GETEVENTS` and no minimum to post
   completions already due. The flush and the final submit use the same
   path: after each non-SQPOLL enter, compare SQ heads and check the last
   consumed SQE for a split (invariant 6), before any retry or slot reuse.
   `-EINTR` enters again only if there was no split. Under `SQPOLL`, publish
   whole chains and wake the thread if it sleeps (`SQ_WAKEUP`, checked
   after a full fence); the wake enter does not count consumed SQEs;
6. returns 0 without waiting if a non-SQPOLL submit left pending SQEs
   intact for another call. Otherwise it loops: it returns 0 when a wake
   completion is in the CQ, when `want` completions are, when the deadline
   has passed, or when `min_wait_ns` has elapsed since the call and one
   completion exists. The wait enters are `GETEVENTS | EXT_ARG` with a
   stack `struct io_uring_getevents_arg` holding a relative timeout, and
   never submit work.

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
CQEs between head and tail through `vsr_io_ring_cqe`, up to `capacity`,
and advances the head once. A wake completion bypasses conversion: the eventfd is read to reset it,
and a wake poll whose multishot ended is re-armed by the next
`submit_and_wait`.

### Registration

The library kit installs or clears individual buffer regions and provided
rings. The application sets up its sparse tables itself. The test driver
also supplies the test executor's table registration and slot-update calls.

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
  16-bit tail, which overlays entry 0, with a release store. If cached
  room does not suffice, it reads the kernel's head (`IORING_REGISTER_PBUF_STATUS`,
  decisions/provided-ring-head) through the kit's ordinary ring fd.
  This register call waits for neither disk nor network and runs on the one
  thread that prepares, submits and registers. Only a query advances the
  cached head, so expect one about once per ring's worth of buffers provided
  in normal operation. A failed query returns its negative errno; insufficient
  room after a successful query returns `-ENOSPC`.

### Clock, entropy and wake

In the test driver, `now` is `CLOCK_MONOTONIC`, kept below `VSR_NO_DEADLINE`, and 0 if
`clock_gettime` fails. `random` is
`getrandom(2)`. `wake` writes 1 to the eventfd, from any thread; the
ring's multishot `POLL_ADD` on it posts the completion that ends a wait.
The write's `EAGAIN` is ignored: a saturated counter means a wake is
already pending.

### Test driver deinit

`uring_executor_deinit` never publishes a local SQ tail or submits an SQE,
including after a split. On SQPOLL it waits for the SQ thread to consume
only the entries already published, waking it if needed. Then in rounds
it cancels in-flight requests with `IORING_REGISTER_SYNC_CANCEL` (`ANY |
ALL`, with a 10 ms timeout), enters with `GETEVENTS` and zero submissions,
and discards CQEs. The drain has a one-second budget. The driver returns a
sticky error or a drain failure rather than telling the caller to reclaim
possibly live storage. It unregisters the ring index, unmaps the
kernel-owned pages and closes the ring and eventfd. It does not free any
caller storage.

Cancel does not prove that outstanding work can no longer touch memory;
for instance a zero-copy send may still owe a `NOTIF`. Its caller must see
such work complete before reusing its targets. The kernel finishing a
closed ring can still write its own pages, which is why the test driver
maps kernel-owned pages rather than using `NO_MMAP`.

### The executor contract

The kit and simulation share the record semantics below. The simulation
and Linux test driver expose the additional executor calls in `vsr-sim.h`.
Every result is the operation's result or a negative errno. Completions
of independent records may be reaped in any order. `user_data` is returned
unchanged. Unless stated, a record produces exactly one completion.
Where a flag is named after an
io_uring flag, its semantics are io_uring's. The cases the kernel decides
were settled by the conformance suite
(decisions/executor-contract-conformance,
decisions/executor-close-and-unregister,
decisions/executor-conformance-cases, decisions/executor-review-rules,
decisions/zero-copy-completion-count).

Record flags:

| Flag | Meaning |
| --- | --- |
| `LINK` | The next record of the same batch runs after this one succeeds. Success for READ, READV, WRITE, WRITEV, SEND and a non-multishot RECV is a result equal to the requested length, for every other opcode a non-negative result. On failure every remaining record of the chain completes `-ECANCELED`. A chain never spans batches |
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
| SETSOCKOPT, GETSOCKOPT | `op_flags = level << 16 \| name`, `addr`/`length` the value; result 0, or for GET the value's length. GETSOCKOPT serves `SOL_SOCKET` only; other levels complete `-EOPNOTSUPP`. The simulation serves `SO_KEEPALIVE` and, on `AF_INET`, `SO_REUSEADDR`; it gets `SO_DOMAIN` and sets `TCP_NODELAY` and `TCP_RTO_MAX_MS` on `AF_INET`; it answers other names `-ENOPROTOOPT` |
| TIMEOUT | fires at `offset` ns (absolute in the executor clock with `ABSOLUTE`, else relative to submission) with `-ETIME`; `-ECANCELED` when cancelled. The simulation adds its clock jitter fault |
| TIMEOUT_UPDATE | `addr2` points at the target's `user_data` (`uint64_t`), `offset` the new expiry, `ABSOLUTE` as for TIMEOUT; result 0 or `-ENOENT` |
| CANCEL | targets `offset` as `user_data`, or with `BY_FD` every record on `fd` (the object `fd` names now, as io_uring compares files; `-EBADF` when `fd` is closed). `ALL` cancels every match, else one, which one is unspecified. Result: the count with `ALL`, 0 when one was cancelled, `-ENOENT` when none matched, `-EALREADY` when the target is already completing. Cancelled records complete `-ECANCELED`; multishot ones end |
| FILES_UPDATE | io_uring's `FILES_UPDATE` (decisions/pure-engine-primitives): installs the `length` descriptors at `addr` (`int32_t`, `-1` empties a slot) into the registered slots from `offset`. Each slot takes its own reference; the descriptors stay open and the caller's, and are read when the record runs. Result: the count updated before the first failure, else `-EBADF` (a bad descriptor), `-EINVAL` (slots beyond the table or before registration, `length` 0, `FIXED_FILE`, `FIXED_BUFFER`, `BUFFER_SELECT` or `DIRECT`), `-EFAULT` (`addr` NULL). In a chain its success is a non-negative result |
| PROVIDE | Appends the `length` `vsr_io_buffer`s at `addr` to ring `buffer_group` before the batch runs, so a receive armed in the batch sees them. The array is read when the record is translated or executed by the prepass. On Linux the append is a userspace operation, with a head query only when cached room is insufficient. No completion on success; on failure one with the append or query's errno. A flag, or a `LINK` record before it, is `-EINVAL`: it is never part of a chain |
| GETDENTS | Lists a directory (decisions/directory-listing). `fd` and `addr` name it as in OPENAT; `addr2` and `length` are a buffer aligned to 8 bytes; `offset` is 0, or the `position` of the last entry read. Fills the buffer with whole `struct vsr_io_dirent` entries, laid out as `getdents64(2)` writes them; result their bytes, 0 past the last entry, `-EINVAL` when the next one doesn't fit, else as OPENAT with `O_DIRECTORY`. `.` and `..` may be among them, the order is unspecified, and `type` may be `DT_UNKNOWN`. A read may stop before the buffer is full, after at least one entry: the kernel ends it early when the thread has a signal or task work pending. Only 0 says that the listing is over. While no name of the directory changes, reads from 0 to the end give each entry once. A flag, or a `LINK` record before it, is `-EINVAL`: it is never part of a chain. On the ring it blocks the caller of `vsr_io_ring_prep` (and thus the Linux test driver's `submit_and_wait`) while the directory is read |

Test executor calls below are synchronous and executor-wide; only `wake`
may come from another thread. The engine's registrar exposes just the
`update_buffer` and `buffer_ring` operations, with the same registration
semantics.

| Call | Semantics |
| --- | --- |
| `register_files(slots)` | A sparse table of `slots` empty entries, once: a second call is `-EBUSY`; 0 slots, or more than the executor's limit, `-EINVAL` |
| `update_file(slot, fd)` | Installs `fd`, which the executor then owns; `CLOSE` with `FIXED_FILE`, or `update_file(slot, -1)`, closes it, though records pending on it keep the object as under CLOSE. `-EBADF` for a bad `fd`; `-EINVAL` for a slot outside the table or before registration. The engine installs through `FILES_UPDATE` records instead |
| `register_buffers(regions)` | A sparse table, once: a second call is `-EBUSY`; 0 regions, or more than the executor's limit, `-EINVAL` |
| `update_buffer(index, region)` | Installs or clears (`NULL`) a region; `-EINVAL` for an index outside the table or before registration. Replacing a region a pending record uses is a caller error: the simulation answers `-EBUSY`, the ring 0, and the kernel keeps the old registration alive until those records complete |
| `buffer_ring(group, entries, flags, memory)` | Registers ring `group` of `entries` (a power of two, at most 32768) over `memory`: page-aligned, at least `16 * entries` bytes, the caller's again once the ring is unregistered by `entries == 0`. `INCREMENTAL` selects incremental consumption. A registered group: `-EEXIST`; unregistering an unknown group: `-ENOENT`; bad arguments: `-EINVAL`. The ring holds 8 groups and refuses a ninth with `-ENOSPC`. Unregistering with receives pending is allowed: the buffers are the caller's at once, and each pending receive ends with `-ENOBUFS` at its next delivery |
| `provide(group, buffers, count)` | Appends buffers at the ring's tail; ids are the caller's, 16-bit. A full ring: `-ENOSPC`; an unknown group: `-ENOENT`. The engine provides through `PROVIDE` records; the call serves a caller's own rings |
| `submit_and_wait(sqes, count, taken, want, min_wait_ns, deadline_ns)` | Takes records and waits as described in `vsr-sim.h` and under "Submitting and waiting in the test driver" above. `*taken` (`taken` may be NULL) is `count` on success; on the ring it counts records placed, not SQEs consumed. The driver can return 0 before waiting when a short at a chain boundary leaves SQEs pending or CQ pressure requires a reap. A timeout is a normal return, never `-ETIME`. On a retryable refusal, the caller keeps the untaken suffix, except already executed standalone `PROVIDE` records when `*taken > 0`. A split on the ring is sticky (`-EIO`); placement does not promise completion of the severed suffix. Other sticky errors are described under "Failure handling". A record whose `user_data` is `UINT64_MAX` makes the call return `-EINVAL` before anything is submitted, `*taken` 0; so does a `want` above CQ size on the ring. The simulation's completion queue has no size limit and the simulation takes a batch whole or refuses it |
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

- **The engine** ([engine.md](engine.md)) never calls an executor, and its
  primitives never call the registrar. Run-time registration goes out as
  `FILES_UPDATE` and `PROVIDE` records.
- **The application** supplies kit storage and drives its ring, routing
  completions by the owner tag in `user_data`'s top byte.
- **The simulation** ([sim.md](../sim.md)) implements the same contract.
  Where Linux and the simulation answer differently within it, see
  open/sim-kernel-divergence.
- **Links** choose each send's flags (decisions/send-flag-rule), and so
  whether a send is zero-copy and fixed-buffer.
- **The kernel** decides what the contract leaves open: short counts,
  which record a CANCEL without `ALL` takes, and the timing of
  `-EALREADY`.

## Failure handling

- **Init.** Kit init only validates storage and arguments. The driver
  returns setup, mapping, registration or eventfd errors as they came and
  closes what it opened. `-ENOSYS` and `-EPERM` from setup indicate that the
  kernel does not provide io_uring to the caller.
- **A record's failure** is its completion's result, through an injected
  NOP if prep rejects it. `PROVIDE` failures and `GETDENTS` results also
  complete through a NOP, unchained.
- **A ring error in the test driver.** A shortage or environment errno is
  normally returned once, with `*taken` counting records placed, not
  kernel-consumed SQEs. A mid-batch flush that leaves insufficient room
  without SQPOLL returns `-EBUSY`. The final submit and waits permit
  `-EAGAIN` and `-EBUSY` so the caller can reap and retry. A programming
  errno is sticky. So is an error leaving `*taken` inside an oversized
  chain or at zero if the provision prepass already ran. A split chain is
  always sticky `-EIO`, independent of the errno classification, and the
  remaining entries will not complete through a later submission.
- **Registration calls** return their errno and leave the kit's tables
  unchanged on failure.
- **The test driver's `random`** retries `getrandom` on `EINTR` and aborts
  on any other failure or a zero-byte result before the request is filled.
  The borrowed-ring kit does not obtain entropy.
- **Test driver deinit** may return an error; its caller must not reclaim
  possibly live storage based on close alone.

## Tests

- `tests/unit/uring_translate` uses public prep and CQE conversion in test
  memory without a ring. It checks opcode and flag mappings, rejected
  records' NOP results and links, synchronous provision and listing,
  `FIXED_BUFFER` bounds, per-slot auxiliaries, named direct completions and
  CQE flags and buffer IDs. It also checks layout, init and the registrar.
- `tests/integration/uring_smoke` runs every opcode and flag against the
  kernel through the test driver and kit over four rings: default, `SQPOLL`
  (10 ms idle), NAPI (20 us busy poll) and both. A variant the machine
  refuses with `EPERM` is reported and skipped. It also covers a full SQ
  mid-batch with chains, the wake from another thread, and what each
  variant changes, such as reading back the NAPI registration. On the
  default ring, borrowed prep refills a buffer the kernel consumed, then
  returns `-ENOSPC` through a CQE without overwriting live buffers.
- `tests/integration/uring_shared` creates, submits, reaps and closes its own
  ring. An adopted TCP socket (IPv6 loopback when available, otherwise IPv4)
  becomes linked and receives a byte through real engine completions. The
  test exports the engine's registered
  file with `IORING_OP_FIXED_FD_INSTALL` to read back the per-socket
  retransmission ceiling with `getsockopt(2)`. A native eventfd read between
  engine batches returns its own tag, byte count and value without reaching
  the engine. A second
  native read succeeds on the same ring after the engine closes and the
  engine and kit storage are freed.
- `tests/integration/uring_refusals` scripts the test driver's raw enters
  on real rings: mid-batch flush, final submit, wait and reap. It checks
  rollback before the `PROVIDE` prepass, `*taken` versus consumed, and
  sticky errors. A shortened enter really consumes a prefix: a split
  during flush or final submit is fatal and the suffix never enters,
  whereas entries after a short at a boundary can be submitted. Its
  SQPOLL case holds a published entry back from the kernel until teardown
  retries the wake, checking that teardown waits for that work without
  publishing any more. An unavailable SQPOLL ring skips that case.
- `tests/integration/executor_conformance` runs the contract over the
  simulation and three ring columns, `uring`, `uring-sqpoll` and
  `uring-napi`, and through the fault-injecting wrapper at rate zero over
  each executor; over the wrapper alone, `faulty_rates` turns every fault
  on and checks each kind was injected and every byte still arrived.
  Loopback sockets carry no NAPI id, so the NAPI runs cover
  the registration and every path with busy polling on, not the polling of
  a device queue.

## Known limits

- After an abrupt process exit, the condition for safely reopening the same
  log is not established (open/reopen-after-process-exit).

- NAPI busy polling is never tested against a device queue
  (open/test-uring-napi-device).
- Some conformance rows skip over the ring, two of them on every runner
  (open/test-ring-conformance-skips).
- No zero-copy receive (open/uring-zero-copy-receive) or store-only IOPOLL
  path (open/uring-store-iopoll).
- The contract leaves some record shapes open, and the two executors
  answer them differently (open/executor-unsettled-shapes).
- The kit holds at most 8 buffer-ring groups (`VSR_IO_RING_GROUPS`).
- A `FILES_UPDATE` whose `offset + length` wraps 64 bits escapes the
  table check (open/uring-files-update-offset-wrap).
- A batch that outsizes the SQ (a chain longer than it, or `PROVIDE`
  records that leave no room for the first chain) makes a flush's
  shortage errno fatal ("Failure handling").
