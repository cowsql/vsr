# The engine's primitives are pure: they make no executor call and no system call

Governs: `src/io/engine.c`, `include/vsr-io.h`, `src/io/loop.c`, `tests/lib/pure_executor.h`, `tests/lib/pure_executor.c`, `tests/lib/io_world.c`, `tests/unit/engine.c`, `tests/unit/uring_translate.c`, `tests/integration/executor_conformance.c`
Formerly: io-design 133

`vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit` and `vsr_io_prepare`,
and every module function they reach, compute over caller-provided memory
only and make no executor call and no system call. Executor calls are
confined to:

- setup and teardown: `vsr_io_init`, `vsr_io_deinit`, `vsr_io_attach`
  and `vsr_io_detach` (the pool region, the buffer ring, the tails, the
  generator's seed);
- `vsr_io_wake`;
- the loop, `vsr_io_run` or the caller's.

The registration work the planners need at run time is two record kinds:

- `FILES_UPDATE`, io_uring's own opcode, installs descriptors into
  registered slots. Each slot takes its own reference while the
  descriptors stay open.
- `PROVIDE` appends buffers to a ring. The executor runs it itself before
  the batch's other records, so a receive armed in the batch takes them,
  and it completes only when it fails.

`vsr_io_prepare` ends its batch with one `PROVIDE` of the slabs the pool
releases to the ring, and needs a capacity of at least 5: the listener
chain and that record. `limits.batch` has the same minimum. Listener
setup, like all run-time registration, goes through the executor's
records (decisions/executor-contract-conformance).

`tests/lib/pure_executor` counts or aborts on any executor call made while
armed, and `tests/unit/engine` arms it around every primitive call.

Why: The core's `vsr_step` is pure, and the engine is the same filter one
level down. A pure engine replays exactly from its inputs, runs over any
executor that takes records, and its planners are tested without an
executor's side effects. Purity rules out the executor's entropy mid-step
(link nonces, snapshot ids, the store's generation;
decisions/engine-entropy), a synchronous `update_file` at a link's
takeover and at slot clears (decisions/link-descriptor-takeover), and a
synchronous `provide` at prepare.

Rejected:

- Tolerating "cheap" synchronous executor calls: each breaks the replay
  and the planners' tests as surely as an expensive one.
- A separate provision list in `vsr_io_prepare`'s output: a second output
  every loop must forward in order.
- A kernel opcode for provision: io_uring has none for a registered ring,
  whose tail is memory the executor writes.
