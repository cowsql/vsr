# The executor is the seam and the library owns no loop

Governs: `include/vsr-io.h`, `src/io/loop.c`, `src/io/uring.c`, `include/vsr-sim.h`
Formerly: 1

The seam between deterministic code and the kernel is the executor, a
virtual io_uring. A submission record (`struct vsr_io_sqe`) describes one
kernel operation, a completion record (`struct vsr_io_cqe`) reports its
result, and `struct vsr_io_executor_ops` submits a batch, waits, reaps a
batch, reads the clock, draws entropy, registers files, buffer regions and
buffer rings, provides buffers, and wakes a waiting loop. Where a flag is named after an io_uring flag, its semantics are
io_uring's. Two executors implement it: `vsr_io_uring_*` over a real ring and
the simulation of `vsr-sim.h`; library code is byte-identical over both.

The library owns no loop. Its primitives are `vsr_io_complete`,
`vsr_io_poll`, `vsr_io_submit` and `vsr_io_prepare`; `vsr_io_run` is a
ready-made loop built from them. Every loop form is one of three:

- ready-made: `vsr_io_run` with its hooks;
- caller-owned: the caller runs the four primitives over the library's
  executor, pushes its own records into the same batch and dispatches
  completions by owner tag, which is the shared-ring case by construction;
- pre-existing ring: the caller implements `vsr_io_executor_ops` over its
  own ring, and the engine never sees the difference.

The primitives themselves make no executor call
(decisions/pure-engine-primitives).

Why: every loop form falls out of the four primitives, and sharing one
executor is the shared-ring case by construction, with no extra mechanism.
The same seam lets the simulation stand in for the kernel.

Rejected: loop ownership as the design question, with a separate
shared-ring embedding mechanism added later. Making the executor the seam
removed the question.
