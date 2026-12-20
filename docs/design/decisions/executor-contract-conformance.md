# The executor contract is written once and checked over both executors

Governs: `src/io/uring.c`, `tests/lib/uring_executor.c`, `src/sim/exec.c`, `tests/integration/executor_conformance.c`, `include/vsr-io.h`, `src/io/engine.c`, `src/io/link.c`, `tests/unit/link.c`
Formerly: 45

The executor's semantics are specified once, in the executor contract of
`docs/design/io/uring.md`, and checked by
`tests/integration/executor_conformance`, which runs the same scenarios over
the simulation and over io_uring. Neither executor's behaviour is learned by
probing the kernel. The rules this record fixes:

- The first completion of a zero-copy send the executor accepted carries
  `MORE`, and its `NOTIF` follows. A record refused at translation completes
  once, `MORE` clear (decisions/zero-copy-completion-count).
- `FIXED_BUFFER` addresses are validated against the registered region; one
  outside it is refused at translation with `-EFAULT`. A zero-copy send is
  the exception: the kernel checks its range, so its `-EFAULT` carries
  `MORE` and the `NOTIF` follows.
- Listeners are set up asynchronously through the executor, as records in a
  batch, never by a call that blocks on the ring in `vsr_io_init`. The same
  holds for every run-time registration: descriptors are installed by
  `FILES_UPDATE` records and slabs are provided by `PROVIDE` records, and
  the engine's primitives make no executor call
  (decisions/pure-engine-primitives).
- A failure of that setup is made again after the engine's backoff, or
  is fatal and reported through `vsr_io_stats.failure` for a programming
  errno (decisions/one-accept-at-a-time). A failed `PROVIDE` is always
  fatal (decisions/pool-review-rules).
- The Linux test driver maps kernel-owned ring pages rather than borrowing
  caller memory with `NO_MMAP` (decisions/io-uring-baseline).

The cases the suite settled are in decisions/executor-close-and-unregister,
decisions/executor-conformance-cases and decisions/executor-review-rules.

Why: two implementations of one contract need the contract written down, or
each fills its gaps differently. An init that blocked on the ring would
steal the caller's completions from a shared ring.

Rejected:

- Probing semantics from the kernel: the simulation has no kernel to probe,
  and the kernel's answer is not a contract.
- A synchronous bind in init: it would steal the caller's completions.
