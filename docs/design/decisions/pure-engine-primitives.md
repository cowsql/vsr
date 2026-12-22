# The engine's primitives compute over caller memory without callbacks or system calls

Governs: `src/io/engine.c`, `include/vsr-io.h`, `src/io/loop.c`, `tests/lib/pure_executor.h`, `tests/lib/pure_executor.c`, `tests/lib/io_world.c`, `tests/unit/engine.c`, `tests/unit/uring_translate.c`, `tests/integration/executor_conformance.c`
Formerly: 133

`vsr_io_complete`, `vsr_io_poll`, `vsr_io_submit` and `vsr_io_prepare`,
and every module function they reach, compute over caller-provided memory
only. The engine never calls a record executor. Its two registrar callbacks,
`update_buffer` and `buffer_ring`, are confined to `vsr_io_init`,
`vsr_io_deinit`, `vsr_io_attach` and `vsr_io_detach` to install or clear the
pool region, provided-buffer ring and store tail regions. The engine copies
its seed at init; it does not call out for entropy. The caller drives record
execution and owns the loop and its wakeups.

The registration work the planners need at run time is two record kinds:

- `FILES_UPDATE`, io_uring's own opcode, installs descriptors into
  registered slots. Each slot takes its own reference while the
  descriptors stay open.
- `PROVIDE` appends buffers to a ring before the batch runs, so a receive
  armed in the batch sees them. It completes only when it fails. On Linux
  that work belongs to prep, outside the engine; it queries the kernel's
  buffer-ring head when cached room is insufficient
  (decisions/provided-ring-head).

`vsr_io_prepare` ends its batch with one `PROVIDE` of the slabs the pool
releases to the ring, and needs a capacity of at least 5: a listener
setup through `LISTEN` and that record (decisions/one-accept-at-a-time). `limits.batch` has the same minimum. Listener
setup, like all run-time registration, goes out as records
(decisions/executor-contract-conformance).

`tests/lib/pure_executor` shares accounting for its wrapped executor and
registrar. It counts calls and can abort on a call made while armed;
`tests/unit/engine` arms it around every primitive call.

Why: The core's `vsr_step` is pure, and the engine is the same filter one
level down. A pure engine replays exactly from its inputs and its planners
can be tested without a record driver's side effects. Purity rules out
reading entropy mid-step (decisions/engine-entropy), a synchronous
`update_file` at a link's takeover and at slot clears
(decisions/link-descriptor-takeover), and a synchronous `provide` inside
engine prepare.

Rejected:

- Tolerating "cheap" synchronous calls from the primitives: each breaks
  replay and the planners' tests as surely as an expensive one.
- A separate provision list in `vsr_io_prepare`'s output: a second output
  every loop must forward in order.
- A kernel opcode for provision: io_uring has none for a registered ring,
  whose tail is memory the record translator writes.
