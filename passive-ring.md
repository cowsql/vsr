# The application owns the ring and the loop; vsr is passive

Agreed with the owner. A scratch copy of kv already ran this way: its own ring,
vsr's submit, reap and wake replaced by `abort()`, `kv-loopback` passing.

## Why

vsr should be a kit. An application owns its io_uring, its top-level loop and
its process, and calls vsr's step functions when it chooses. Today the engine's
four primitives (`vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit`,
`vsr_io_prepare`) already work that way, but the ring doesn't: vsr creates it,
submits to it, waits on it and reaps it, and the only example hands the whole
process to `vsr_io_run`.

After this work:

- the application creates the ring, with the flags it wants, and injects it;
- vsr never creates, submits to, waits on, reaps or closes a ring;
- `vsr_io_run` and vsr's own ring are gone from the public API;
- `examples/kv` shows the one way to use vsr, with no dependency beyond libc.

## What an application writes

```c
/* Once. */
fd = io_uring_setup(...);            /* the app's flags and sizes */
/* the app registers a sparse file table and a sparse buffer table */
vsr_io_ring_init(memory, size, &(struct vsr_io_ring_options){
    .ring_fd = fd, .sqes = sqes, .sq_entries = n, .cq_entries = m,
    .file_slots = f, .buffer_regions = b}, &kit);
options.registrar = vsr_io_ring_registrar(kit);
vsr_io_init(&options, ...);

/* Each iteration. */
for each CQE:
    if (VSR_IO_OWNER(cqe->user_data) == ENGINE) {
        vsr_io_ring_cqe(kit, cqe, &record);
        vsr_io_complete(io, &record, 1);
    } else { ...the app's own... }
do { vsr_io_poll(); ...the app steps...; vsr_io_submit(); } while (work);
if (free SQ entries >= limits.batch + the app's own) {
    vsr_io_prepare(io, now, records, capacity, &count, &deadline);
    for each record: vsr_io_ring_prep(kit, &record, next_sqe());
}
publish the tail; io_uring_enter(submit, wait until deadline);
```

## The public API

The new calls are named `vsr_io_ring_*`, so that they can stand beside the old
`vsr_io_uring_*` until part 3 removes those.

### Added to `vsr-io.h`

| Call | Does |
| --- | --- |
| `vsr_io_ring_layout`, `vsr_io_ring_init` | Size and fill the kit's tables in caller memory, for a ring that exists. `init` makes no system call and checks nothing about the ring |
| `vsr_io_ring_prep(kit, record, sqe)` | Fills exactly one SQE from one record. Never fails: a bad record becomes a NOP that completes with the errno, as today |
| `vsr_io_ring_cqe(kit, cqe, record)` | Turns one CQE into a completion record |
| `vsr_io_ring_registrar(kit)` | The two registrations the engine needs, over `ring_fd`: `update_buffer` and `buffer_ring`. `vsr_io_init`, `vsr_io_attach`, `vsr_io_detach` and `vsr_io_deinit` call them. Nothing else in the engine calls out |

- `struct io_uring_sqe` and `struct io_uring_cqe` are forward-declared, so the
  header needs no kernel header, and works with `<linux/io_uring.h>`, with
  liburing, or with the app's own copy.
- **One record, one SQE.** `PROVIDE` is done in `prep`, on the buffer ring's
  memory, and leaves a NOP with `IOSQE_CQE_SKIP_SUCCESS`. So the app never has
  to ask how many entries it needs.
- **Two system calls stay inside `prep`**, both documented. A `PROVIDE` asks the
  kernel how far it has used the buffer ring (`IORING_REGISTER_PBUF_STATUS`) when
  the last known answer shows too little room: about once per ring's worth of
  buffers, in normal operation, with no disk or network wait. A ring that is
  really full is `-ENOSPC`. The owner agreed to this one. The other is
  `GETDENTS`, which blocks while the directory is read.
  A store lists its directory only while it opens, before it is READY. For one
  group that is process start. An engine that attaches another group later lists
  then too, on the same loop.
- `vsr_io_options.executor` becomes `registrar`. The engine's one draw of
  entropy becomes a seed in `vsr_io_options`, which the app fills.

### Removed

- `vsr_io_run`, `struct vsr_io_hooks`, `wait_min_ns`, `wait_min_complete`.
- `vsr_io_wake`: it only wakes a loop that vsr no longer owns. The app wakes
  its own, for example with an eventfd read on the ring.
- All of `vsr_io_uring_*`: layout, init, deinit, fd, and the options with
  `sqpoll_*` and `napi_*`. All that is now the app's.
- The rule for a refused submission ("keep the records not taken..."). An entry
  the kernel didn't take stays in the app's SQ, and the next enter offers it,
  unless the enter split a linked chain (see "What vsr asks of the ring").
- `vsr_io_stats.waiting` no longer reports refused submissions, and
  `vsr_io_stats.failure` no longer reports enter errors. The app sees both.

### Moved to `vsr-sim.h`

`struct vsr_io_executor` and its ops, with `submit_and_wait` and `reap`. They
are how a simulated node is driven, and no longer part of production. The
records (`struct vsr_io_sqe`, `struct vsr_io_cqe`) stay in `vsr-io.h`: they are
the seam. The simulation gains `vsr_sim_registrar`.

## What vsr asks of the ring

Documented in `vsr-io.h`, never checked:

- Linux 6.18 or later. On an older kernel an unsupported operation fails when it
  first runs, with the kernel's errno. Nothing refuses the start.
- One thread prepares, submits and registers. `SINGLE_ISSUER` is allowed.
- No `IOPOLL`, and the normal SQE and CQE sizes (no `SQE128`, `CQE32` or mixed).
- `SUBMIT_ALL`, so that one bad entry doesn't hold back the ones after it.
- Sparse file and buffer tables registered before `vsr_io_init`, covering the
  ranges that `vsr_io_options` reserves for the engine.
- SQ room for a whole batch before `vsr_io_prepare`, at least `limits.batch`.
- The records of one `vsr_io_prepare` go in order, with nothing between them,
  and are published together: linked chains depend on it. With `SQPOLL`, the
  tail is published only after the whole batch is filled in.
- Every entry filled in is submitted. None is dropped or taken back.
- An enter can take only part of what is published. The rest may be offered
  again only if the taken part ends between chains. Linux ends a chain where the
  enter stopped, so the rest of a split chain would run without waiting for what
  it depends on. The app must never submit it as it stands. kv stops with `EIO`.
- `user_data` with the engine's owner tag is the engine's.
- Before the app frees memory the ring may still write, every record has
  completed or was cancelled and reaped: a closed ring finishes asynchronously.

Recommended, not required: `DEFER_TASKRUN | COOP_TASKRUN`, `NO_SQARRAY`, a
registered ring descriptor. Say that a `DEFER_TASKRUN` ring doesn't reliably
wake epoll or another ring's poll (seen on 7.2.6), so an app that sleeps
elsewhere leaves it out.

## kv

- **No liburing.** `examples/kv-ring.c` and `.h` make the ring with
  `io_uring_setup`, `io_uring_enter` and `io_uring_register` through
  `syscall(2)` and the system's `<linux/io_uring.h>`: setup, the two mappings,
  next SQE, submit and wait with a timeout, reap, cancel all and close. The
  example still sees only `include/*.h`, its own headers and the system's.
- **Its own loop**, in `kv-server.c`, in place of the hooks.
- **Shaped like vsr.** One function is an iteration: it takes the time and
  completion records, and returns records and a deadline. It makes no system
  call. `kv-ring.c` is the only file that knows io_uring, and it stays thin.
- kv's own I/O stays in `vsr_io_sqe` records, through the same `prep`.

That shape is what makes an application simulable. The engine and the app's
records both run over `vsr-sim.h`, and only the thin ring driver is left out. An
operation written straight into an SQE, because vsr has no record for it, is the
app's to fake. Running kv itself in the simulation isn't part of this work: its
listener and signals are still opened with system calls.

## Tests

The tests still need a ring to run over, so the code that is leaving the library
becomes `tests/lib/uring_executor`: setup, enter, wait, reap, drain and wake,
written over `vsr_io_ring_prep` and `vsr_io_ring_cqe`. It implements the
executor interface, so `executor_conformance`, `uring_smoke` and the programs of
`io_world` that use a ring keep running over real ones, SQPOLL and NAPI included
where they are today. `kernel_refusals` runs over the simulation; `uring_refusals`
has the failed enters of a real ring. This is what proves that `prep` and `cqe`
keep the contract.

- `uring_refusals`: the checks of old kernels go with the checks. The rows on
  failed enters move to testing the driver, or go if another test covers them.
- `tests/unit/engine`: the `vsr_io_run` tests go. Any engine behaviour that only
  they covered gets a test over the primitives first.
- `tests/unit/uring_translate` gains `PROVIDE`, `GETDENTS` and a failed record
  through `prep`.
- New: a ring made by the test alone, with records of its own between the
  engine's batches.

## Parts

Each lands by itself with everything working.

1. **kit: fill and read entries on a ring vsr doesn't own.** Add `prep`, `cqe`
   and the init over an existing ring. The current ring executor is rebuilt on
   them, so every ring test covers them. Until part 3 there is no registrar
   type: `vsr_io_ring_registrar` returns a `struct vsr_io_executor` that has
   only `random`, `update_buffer` and `buffer_ring`. The engine asks for no more
   than those three; `vsr_io_run` refuses with `VSR_EINVAL` an executor that
   can't submit, wait and reap, and `vsr_io_wake` does nothing without a `wake`.
   *Check:* the ring tests; the new test of a ring the test makes.
2. **kv: own the ring and the loop** (after 1). `kv-ring.c`, the loop, the
   README. *Check:* `make examples/kv` and `examples/kv-loopback`, in the ASan
   build; `jepsen.yml` runs on the pull request.
3. **api: remove vsr's ring and loop** (after 2). Everything under "Removed" and
   "Moved", the registrar as a type of its own and the seed, kv moved to both, the driver
   into `tests/lib`.
   *Check:* every test on the `Tests:` lines of `uring.md`, `engine.md` and
   `sim.md`; no `io_uring_setup` or `io_uring_enter` left under `src/`;
   `tests/integration/libheader.a`.
4. **order: completions before requests** (after 3). Closes
   open/run-loop-completion-behind-requests, which a loop of the app's own meets
   too. `vsr-io.h` tells the loop to offer COMPLETE and STOP before the other
   events it kept, and `io_world` does so. `vsr_io_submit` still takes a prefix:
   skipping would need a second result to say which events it took.
   *Check:* the record's own recipe, as a regression test; then `takes` in
   `tests/fuzzy/iocluster_clients.c` needs no limit.

## Design documents

Part 3 rewrites `docs/design/io/uring.md`, the loop parts of `overview.md` and
`engine.md`, the README's io_uring section and `docs/development.md`. Decisions:

- rewritten: `executor-is-the-seam` (the records are the seam, and the library
  owns no loop and no ring), `io-uring-baseline`, `pure-engine-primitives`,
  `cross-engine-wakeup`, `errno-classes`, `directory-listing`,
  `runtime-executor-indirection`, `sans-io-application-mode`;
- removed: `ready-made-loop`, `ring-memory-is-the-kernels` (what still holds
  becomes the ring's requirements);
- open problems closed because the code leaves the library:
  `uring-baseline-unchecked-features`, `uring-sqpoll-deinit-drain`,
  `uring-msg-ring`. `uring-store-iopoll` stays, reworded.

## Not in this work

- The latency seen in kv: a lone client's request takes one heartbeat. It is in
  today's kv too, and is looked at later.
- Two rings in one loop. Nothing here prevents it.
- kv in the simulation.

## Open questions

None.
