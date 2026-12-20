## kit: Fill and read entries on a ring vsr doesn't own

Part 1 of the design "The application owns the ring and the loop; vsr is
passive". Add to `include/vsr-io.h`, beside the old `vsr_io_uring_*`, which stay
for now:

- `vsr_io_ring_layout` and `vsr_io_ring_init(memory, size, options, &kit)`: the
  kit's tables in caller memory, for a ring that exists. The options are
  `ring_fd`, `sqes`, `sq_entries`, `cq_entries`, `file_slots` and
  `buffer_regions`. Init makes no system call and checks nothing of the ring.
- `vsr_io_ring_prep(kit, record, sqe)`: fills exactly one SQE from one record,
  and never fails. A bad record becomes a NOP that completes with the errno.
  `PROVIDE` is done here, on the buffer ring's memory, and leaves a NOP with
  `IOSQE_CQE_SKIP_SUCCESS`. `GETDENTS` makes its system calls here and leaves a
  NOP with the result.
- `vsr_io_ring_cqe(kit, cqe, record)`: one CQE to one completion record.
- `vsr_io_ring_registrar(kit)`: for now a `struct vsr_io_executor` with only
  `random`, `update_buffer` and `buffer_ring`, over `ring_fd`.

`struct io_uring_sqe` and `struct io_uring_cqe` are forward-declared in the
header, which includes no kernel header.

The engine accepts an executor with only those three calls. `vsr_io_run` refuses
with `VSR_EINVAL` one that can't submit, wait and reap, and `vsr_io_wake` does
nothing without a `wake`.

The current ring executor in `src/io/uring.c` is rebuilt on `prep` and `cqe`, so
that every ring test covers them. Its contract doesn't change: what a full SQ, a
chain, `*taken` and a `PROVIDE` in a batch mean stays as it is.

The header documents what vsr asks of the ring, as the design lists it. None of
it is checked.

Check: the tests on the `Tests:` line of `docs/design/io/uring.md`; `PROVIDE`,
`GETDENTS` and a failed record through `prep` in `tests/unit/uring_translate`; a
new integration test of an engine on a ring that the test makes, with records of
the test's own on it; `tests/integration/libheader.a`.

Not here: kv, and removing anything public.

## kv: kv owns its ring and its loop

After: kit

Part 2 of the design. `examples/kv` no longer uses `vsr_io_run` or
`vsr_io_uring_*`.

- New `examples/kv-ring.c` and `kv-ring.h`, over `syscall(2)` and the system's
  `<linux/io_uring.h>`: make the ring and its two mappings, register the sparse
  tables, next SQE, submit and wait with a timeout, reap, cancel all and close.
  No liburing, and no dependency beyond libc. As today, kv sees only
  `include/*.h`, its own headers and the system's.
- kv's own loop replaces the hooks. One function is an iteration: it takes the
  time and completion records, and returns records and a deadline. It makes no
  system call, so that it could run over the simulation. `kv-ring.c` is the only
  file that knows io_uring. kv's own I/O stays in `struct vsr_io_sqe` records,
  through the same `prep`.
- It offers COMPLETE events before requests, as today, and calls
  `vsr_io_prepare` only when the SQ has room for a whole batch.
- An entry that an enter didn't take stays in the SQ. Retry it in place unless
  the short enter cut a linked chain: submitting the suffix alone would lose
  the link, so kv stops with an error. A programming errno also stops kv with
  a message.
- Before it frees memory, what is in flight has completed, or was cancelled and
  reaped, also when the start fails halfway.
- kv still exits 77 where the machine can't make a ring (`ENOSYS`, `EPERM`).

`examples/README.md` says that this is how to use vsr, and lists the new file.

Check: `make examples/kv` and `examples/kv-loopback`, in the ASan build. The
Jepsen workflow runs on the pull request, since it changes `examples/`.

Not here: kv in the simulation, and the latency of a lone client, whose every
request takes one heartbeat. That is in kv before this goal too.

## api: Remove vsr's own ring and loop

After: kv

Part 3 of the design. The library owns no loop and no ring.

Removed from the public API and from `src/`:

- `vsr_io_run`, `struct vsr_io_hooks`, `wait_min_ns`, `wait_min_complete`, and
  the engine's memory for that loop;
- `vsr_io_wake`: the application wakes its own loop;
- all of `vsr_io_uring_*`, with the SQPOLL and NAPI options;
- the rule for a refused submission, and what `vsr_io_stats.waiting` and
  `vsr_io_stats.failure` say of submissions. They keep the rest of their
  meaning.

Changed:

- `vsr_io_options.executor` becomes `registrar`, a small interface of its own
  with `update_buffer` and `buffer_ring`. `vsr_io_ring_registrar` returns it,
  and the simulation gains `vsr_sim_registrar`. Nothing else in the engine calls
  out, and only init, deinit, attach and detach call it.
- The engine's entropy becomes a seed in `vsr_io_options`, which the
  application fills.
- `struct vsr_io_executor` and its ops move to `vsr-sim.h`: they are how a
  simulated node is driven. The records stay in `vsr-io.h`.
- `examples/kv` follows.

The code that leaves the library, setup, enter, wait, reap, drain and wake,
becomes `tests/lib/uring_executor`, over `vsr_io_ring_prep` and
`vsr_io_ring_cqe`. So `io_world`, `executor_conformance`, `uring_smoke`,
`uring_faults` and `kernel_refusals` still run over real rings as well as the
simulation, SQPOLL and NAPI included. In `uring_refusals`, the checks of old
kernels go, since nothing refuses them any more; the rows on failed enters test
the driver, or go where another test covers them. Engine behaviour that only the
`vsr_io_run` tests covered gets a test over the primitives before those go.

Documents: the design's "Design documents" section lists the area docs to
rewrite, the decisions to rewrite or remove, and the open problems that close
because their code leaves the library.

Check: every test on the `Tests:` lines of `docs/design/io/uring.md`,
`docs/design/io/engine.md` and `docs/design/sim.md`; `make examples/kv` and
`examples/kv-loopback`; `tests/integration/libheader.a`; no call of
`io_uring_setup` or `io_uring_enter` under `src/`; `tools/docs check`.

## order: Completions go before requests

After: api

Part 4 of the design. Closes
`docs/design/open/run-loop-completion-behind-requests.md`: a primary can stop for
good when a COMPLETE waits behind a REQUEST that the engine refuses with `AGAIN`.

- `include/vsr-io.h` tells an application's loop to offer COMPLETE and STOP
  before the other events that it kept.
- `tests/lib/io_world` does so.
- `vsr_io_submit` still takes a prefix. Going past an event would need a second
  result to say which ones it took.
- `takes` in `tests/fuzzy/iocluster_clients.c` loses the limit that hid this.
- The open problem's record goes.

Check: a regression test after the record's recipe, which fails before the
change; then the recipe's own run of `tests/fuzzy/iocluster`; and the tests over
`io_world`.
